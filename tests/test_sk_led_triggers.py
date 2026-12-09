#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Compile the actual LOS worker and PON carrier function with mock LED subscribers.

This tests our driver routing, not the kernel LED core or physical lamps. CI uses
the host C compiler; Windows can also use a standalone Zig compiler.
"""
import argparse
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

# On the 6.18 line the driver was a copy in this repository, so the test
# read it from here.  On the 7.3 line the driver is the tree's own, and the
# tree's copy is the one the board runs - so the functions under test are
# taken out of the tree that was just built.  The repository's own copy of
# the PON half is not the whole story either: the LED worker lives in the
# tree's zx279133-main.c, which this repository does not carry at all.
DRIVER = 'drivers/net/ethernet/zte'


def function(source, signature):
    start = source.index(signature)
    end = source.index('\n}', start) + 2
    return source[start:end]


STUBS = r'''
#include <stdbool.h>
#include <stdint.h>
#define LED_OFF 0
#define LED_FULL 255
#ifndef NULL
#define NULL ((void *)0)
#endif
typedef uint8_t u8;
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, val) ((x) = (val))
#define ZX279133_DATAPATH_USER_WAN (1U << 0)
#define ZTE_PON_MODE_10GEPON_SYM 3
#define container_of(ptr, type, member) ((type *)((char *)(ptr) - __builtin_offsetof(type, member)))
#define to_delayed_work(ptr) container_of(ptr, struct delayed_work, work)
#define msecs_to_jiffies(ms) (ms)
#define CHECK(condition) do { if (!(condition)) return (__LINE__ % 250) + 1; } while (0)
struct mutex { int locked; };
static int fake_current_task;
#define current ((void *)&fake_current_task)
static void mutex_lock(struct mutex *m) { m->locked++; }
static void mutex_unlock(struct mutex *m) { m->locked--; }
struct work_struct { int unused; };
struct delayed_work { struct work_struct work; };
struct gpio_desc { int value; };
struct led_trigger { int brightness; int *subscriber; };
struct device { int unused; };
struct device_attribute { int unused; };
struct net_device { int carrier; struct device dev; };
struct zx279133_pon_hw_ops { int unused; };
struct zx279133_eth {
    struct net_device *ndev;
    struct delayed_work pon_led_work;
    struct gpio_desc *opsd_gpio;
    struct led_trigger *los_trigger;
    struct led_trigger *pon_led;
    struct zx279133_pon_hw_ops pon_hw_ops;
    struct mutex datapath_lock;
    void *pon_reinit_owner;
    unsigned int datapath_users;
    bool datapath_failed;
    bool wan_phylink_started;
    bool pon_o5_ready;
    bool pon_epon_10g_us;
    u8 pon_mode;
    bool pon_serdes_attr_ok;
    bool pon_bosa_attr_ok;
};
static struct device_attribute dev_attr_pon_serdes;
static struct device_attribute dev_attr_pon_bosa;
static int scheduled, delay, cancelled, unregistered_pon, unregistered_los, ops_unregistered, attrs_removed;
static void *system_dfl_wq;
static int gpiod_get_value_cansleep(struct gpio_desc *gpio) { return gpio->value; }
static void led_trigger_event(struct led_trigger *trigger, int brightness) {
    if (!trigger) return;
    trigger->brightness = brightness;
    if (trigger->subscriber) *trigger->subscriber = brightness;
}
static void led_trigger_unregister_simple(struct led_trigger *trigger) {
    if (!trigger) return;
    if (trigger->brightness == 111) unregistered_pon = cancelled;
    else unregistered_los = cancelled;
}
static void schedule_delayed_work(struct delayed_work *work, int ms) {
    (void)work; ++scheduled; delay = ms;
}
static void queue_delayed_work(void *wq, struct delayed_work *work, int ms) {
    (void)wq; schedule_delayed_work(work, ms);
}
static void cancel_delayed_work_sync(struct delayed_work *work) { (void)work; cancelled = 1; }
static void zx279133_pon_hw_unregister_ops(const struct zx279133_pon_hw_ops *ops) {
    (void)ops; ops_unregistered = cancelled;
}
static void device_remove_file(struct device *dev, const struct device_attribute *attr) {
    (void)dev; (void)attr; attrs_removed++;
}
static void netif_carrier_on(struct net_device *dev) { dev->carrier = 1; }
static void netif_carrier_off(struct net_device *dev) { dev->carrier = 0; }
'''

CASES = r'''
int main(void) {
    int los_lamp = 0, pon_lamp = 0, i, previous;
    struct gpio_desc sensor;
    struct led_trigger los, pon;
    struct zx279133_eth eth = {0};
    struct net_device wan = {0};
    los.brightness = 0; los.subscriber = &los_lamp;
    pon.brightness = 0; pon.subscriber = &pon_lamp;
    eth.ndev = &wan;
    eth.opsd_gpio = &sensor; eth.los_trigger = &los; eth.pon_led = &pon;
    sensor.value = 0;
    zx279133_pon_led_work(&eth.pon_led_work.work);
    CHECK(los_lamp == LED_FULL && delay == 200);
    sensor.value = 1;
    zx279133_pon_led_work(&eth.pon_led_work.work);
    CHECK(los_lamp == LED_OFF);

    /* User switches LOS LED to none/default=0, then the input changes repeatedly. */
    los.subscriber = 0; los_lamp = LED_OFF;
    for (i = 0; i < 200; ++i) {
        sensor.value = i & 1;
        zx279133_pon_led_work(&eth.pon_led_work.work);
        CHECK(los_lamp == LED_OFF);
    }
    /* A different trigger/permanent-on has the same exclusive ownership. */
    los_lamp = LED_FULL; sensor.value = 1;
    zx279133_pon_led_work(&eth.pon_led_work.work);
    CHECK(los_lamp == LED_FULL);
    los.subscriber = &los_lamp;
    zx279133_pon_led_work(&eth.pon_led_work.work);
    CHECK(los_lamp == LED_OFF);
    sensor.value = 0;
    zx279133_pon_led_work(&eth.pon_led_work.work);
    CHECK(los_lamp == LED_FULL);
    sensor.value = -5;
    zx279133_pon_led_work(&eth.pon_led_work.work);
    CHECK(los_lamp == LED_FULL);
    eth.los_trigger = 0; sensor.value = 1;
    zx279133_pon_led_work(&eth.pon_led_work.work);
    previous = scheduled; eth.opsd_gpio = 0;
    zx279133_pon_led_work(&eth.pon_led_work.work);
    CHECK(scheduled == previous);

    /* Unified hardware PON O5 callback drives both eth0 carrier and zx279133-pon LED. */
    eth.los_trigger = &los;
    wan.carrier = 0;
    zx279133_pon_hw_cb_set_o5_state(NULL, true, 7);
    CHECK(wan.carrier == 0 && pon_lamp == 0);
    /* Without WAN datapath user, carrier stays OFF while O5 state & LED update. */
    eth.datapath_users = 0;
    zx279133_pon_hw_cb_set_o5_state(&eth, true, 7);
    CHECK(wan.carrier == 0 && pon_lamp == LED_FULL && eth.pon_o5_ready == true && eth.pon_mode == 7);
    CHECK(eth.datapath_lock.locked == 0);
    /* With datapath_failed=true, carrier stays OFF even when WAN user is present. */
    eth.datapath_users = ZX279133_DATAPATH_USER_WAN;
    eth.datapath_failed = true;
    zx279133_pon_hw_cb_set_o5_state(&eth, true, 7);
    CHECK(wan.carrier == 0 && eth.datapath_lock.locked == 0);
    eth.datapath_failed = false;
    /* Healthy WAN datapath user: O5 brings carrier ON and sets pon_epon_10g_us for 10GEPON_SYM. */
    zx279133_pon_hw_cb_set_o5_state(&eth, true, 7);
    CHECK(wan.carrier == 1 && pon_lamp == LED_FULL && eth.pon_o5_ready == true && eth.pon_mode == 7 && !eth.pon_epon_10g_us);
    CHECK(eth.datapath_lock.locked == 0);
    zx279133_pon_hw_cb_set_o5_state(&eth, true, ZTE_PON_MODE_10GEPON_SYM);
    CHECK(wan.carrier == 1 && eth.pon_epon_10g_us == true);
    /* Reentrant call while pon_reinit_owner == current must not double-lock datapath_lock. */
    eth.pon_reinit_owner = current;
    eth.datapath_lock.locked = 1;
    zx279133_pon_hw_cb_set_o5_state(&eth, false, 7);
    CHECK(wan.carrier == 0 && pon_lamp == LED_OFF && eth.pon_o5_ready == false && eth.datapath_lock.locked == 1);
    eth.pon_reinit_owner = NULL;
    eth.datapath_lock.locked = 0;
    pon.subscriber = 0; pon_lamp = LED_OFF;
    for (i = 0; i < 200; ++i) {
        zx279133_pon_hw_cb_set_o5_state(&eth, (i & 1) != 0, 7);
        CHECK(pon_lamp == LED_OFF && wan.carrier == (i & 1));
    }
    pon_lamp = LED_FULL;
    zx279133_pon_hw_cb_set_o5_state(&eth, false, 7);
    CHECK(pon_lamp == LED_FULL && wan.carrier == 0);
    pon.subscriber = &pon_lamp;
    zx279133_pon_hw_cb_set_o5_state(&eth, false, 7);
    CHECK(pon_lamp == LED_OFF);
    eth.pon_led = 0;
    zx279133_pon_hw_cb_set_o5_state(&eth, true, 8);
    CHECK(wan.carrier == 1 && eth.pon_mode == 8);

    /* Teardown order: cancel delayed work before unregistering LED triggers and pon_hw_ops. */
    eth.pon_led = &pon; pon.brightness = 111; los.brightness = 222;
    cancelled = 0;
    zx279133_pon_led_cancel(&eth);
    CHECK(cancelled && unregistered_pon && unregistered_los);
    cancelled = 0; eth.pon_serdes_attr_ok = true; eth.pon_bosa_attr_ok = true;
    zx279133_pon_cleanup(&eth);
    CHECK(cancelled && ops_unregistered && attrs_removed == 2 && !eth.pon_serdes_attr_ok && !eth.pon_bosa_attr_ok);
    return 0;
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--tree', required=True, type=Path,
                        help="the prepared 7.3 tree; the driver under test is the tree's")
    parser.add_argument('--cc', default=shutil.which('cc') or shutil.which('gcc') or shutil.which('clang') or shutil.which('zig'))
    args = parser.parse_args()
    if not args.cc:
        parser.error('C compiler required; pass --cc (CI must not silently skip this test)')
    driver = Path(args.tree) / DRIVER
    assert not (driver / 'zx279133-pon.c').exists(), 'retired legacy zx279133-pon.c must not exist in tree'
    main_c = (driver / 'zx279133-main.c').read_text(encoding='utf-8')
    assert 'led_set_brightness(' not in main_c, 'driver bypasses LED trigger ownership'
    assert 'devm_led_get(' not in main_c, 'driver still directly owns a lamp'
    assert 'led_trigger_register_simple("zx279133-los"' in main_c
    assert 'led_trigger_register_simple("zx279133-pon"' in main_c
    assert 'devm_add_action_or_reset(dev, zx279133_pon_cleanup, eth)' in main_c
    source = STUBS + '\n'.join([
        function(main_c, 'static void zx279133_pon_led_work('),
        function(main_c, 'static void zx279133_pon_hw_cb_set_o5_state('),
        function(main_c, 'static void zx279133_pon_led_cancel('),
        function(main_c, 'static void zx279133_pon_cleanup('),
    ]) + CASES
    with tempfile.TemporaryDirectory(prefix='sk-led-triggers-') as tmp:
        directory = Path(tmp)
        cfile, executable = directory / 'test.c', directory / 'test.exe'
        cfile.write_text(source, encoding='utf-8')
        command = [args.cc]
        if Path(args.cc).stem.lower() == 'zig':
            command.append('cc')
        command += ['-std=c11', '-O0', '-Wall', '-Wextra', '-Werror', str(cfile), '-o', str(executable)]
        result = subprocess.run(command, capture_output=True, text=True, timeout=60)
        assert result.returncode == 0, result.stdout + result.stderr
        result = subprocess.run([str(executable)], capture_output=True, text=True, timeout=10)
        assert result.returncode == 0, f'C assertion failed (line modulo 250 + 1): {result.returncode}\n{source}'
    print('PASS: actual unified driver functions: optical LOS + pon-hw O5 carrier/LED, 400 manual-override updates, restore-auto, missing sensor/trigger and cleanup order')


if __name__ == '__main__':
    main()
