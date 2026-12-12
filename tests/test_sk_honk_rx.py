#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Host exercise of patch 630's actual C admission/queue functions.

No devices, BPF or routes touched. Stubs model queue/refs, not concurrency/DMA.
"""
from pathlib import Path
import re
import runpy
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
PREP = runpy.run_path(str(ROOT / "tools/prepare-sk-kernel-73.py"))
PATCH = dict(PREP["load_lock"]()["local_patches"])["630-sk-honk-post-policy-rx.patch"]
SRC = {s["path"]: "\n".join(s["added"]) + "\n" for s in PREP["patch_sections"](PATCH)}
TUN = SRC["drivers/net/tun.c"]


class RX(unittest.TestCase):
    def test_disabled(self):
        self.assertIn("default n", SRC["drivers/net/Kconfig"])
        for name, content in SRC.items():
            if name != "drivers/net/Kconfig":
                self.assertFalse(subprocess.check_output(
                    ["cc", "-x", "c", "-E", "-P", "-nostdinc", "-"],
                    text=True, input=content).strip(), name)
        for config in (ROOT / "configs").glob("*.config"):
            self.assertNotIn("CONFIG_TUN_ZX279133_HONK_RX=y", config.read_text())
        self.assertIn("new->sk_honk_idm_head = NULL;", SRC["net/core/skbuff.c"])
        self.assertEqual(SRC["net/core/skbuff.c"].count("skb->sk_honk_idm_head = NULL;"), 2)
        self.assertEqual(TUN.count("memset(&tfile->honk_flow, 0,"), 2)
        self.assertIn("consume_skb(skb);\n\t\t\tgoto queued;", TUN)
        self.assertNotIn("ndo_xdp_xmit", TUN)

    def test_producer(self):
        abi = re.search(r"struct sk_honk_v1 \{.*?#define SK_HONK_SET .*?\n", TUN, re.S)[0]
        functions = TUN[TUN.index("static bool tun_sk_honk_lan("):]
        functions = functions[:functions.index("\n}\n#endif", functions.index("static bool tun_sk_honk_queue(")) + 3]
        driver = SRC["drivers/net/ethernet/zte/zx279133-idm.c"]
        body = driver[driver.index("if (onu_meta"):driver.rindex("#endif")]
        with tempfile.TemporaryDirectory() as temp:
            test = Path(temp) / "test"
            cpp = PREAMBLE + abi + STUBS + functions + HARNESS.replace("/*RX*/", body)
            subprocess.run(["cc", "-std=gnu11", "-O2", "-Wall", "-Werror", "-x", "c", "-",
                            "-o", test], text=True, input=cpp, check=True)
            subprocess.run([test], check=True)


PREAMBLE = r"""
#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <linux/if_tun.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
typedef uint32_t u32;
typedef uint16_t u16;
typedef uint8_t u8;
#define __user
"""

STUBS = r"""
#define CONFIG_NET_SWITCHDEV 1
#define CONFIG_SKB_DECRYPTED 1
#define TUN_FEATURES (IFF_NO_PI|IFF_MULTI_QUEUE|IFF_VNET_HDR)
#define CHECKSUM_PARTIAL 3
#define XDP_PACKET_HEADROOM 256
#define PAGE_SIZE 4096
#define MEM_TYPE_PAGE_POOL 2
#define SKB_WITH_OVERHEAD(n) ((n)-320)
#define IS_ALIGNED(a,b) (!((a) % (b)))
#define READ_ONCE(v) (v)
#define BIT(n) (1U << (n))
#define ZX279133_MCODE_BOARD_CRC 0x4bf7b70bU
#define ZX279133_IDM_RX_FRAME_OFFSET 128
#define net_eq(a,b) (init_ns)
#define capable(x) (admin)
#define of_machine_is_compatible(x) (board)
#define copy_from_user(d,s,n) (memcpy(d,s,n),0)
#define rcu_read_lock() ((void)0)
#define rcu_read_unlock() ((void)0)
#define spin_lock_bh(l) ((void)0)
#define spin_unlock_bh(l) ((void)0)
#define skb_is_redirected(s) ((s)->redirected)
#define skb_shared(s) ((s)->shared)
#define skb_cloned(s) ((s)->cloned)
#define skb_is_nonlinear(s) ((s)->nonlinear)
#define skb_is_gso(s) ((s)->gso)
#define skb_zcopy(s) ((s)->zcopy)
#define skb_metadata_len(s) ((s)->meta)
#define skb_vlan_tag_present(s) ((s)->vlan)
#define skb_network_header(s) ((s)->data)
#define skb_headroom(s) ((s)->data-(s)->head)
#define skb_end_offset(s) ((s)->end)
#define skb_mac_header_was_set(s) (1)
#define skb_mac_header(s) ((s)->data-14)
#define virt_to_page(h) (&pg)
#define page_pool_page_is_pp(p) ((p)->pp)
#define PageCompound(p) ((p)->compound)
#define page_ref_count(p) ((p)->refcount)
#define page_to_netmem(p) (p)
#define netmem_get_pp_ref_count_ref(p) (&(p)->refs)
#define atomic_long_read(p) (*(p))
#define page_pool_ref_page(p) ((p)->refs++)
#define tun_xdp_to_ptr(f) (f)
#define __ptr_ring_check_produce(r) (full)
#define zx279133_rx_page_pool(p) ((p)->pool)
#define page_address(p) (area)
struct net_device {unsigned ifindex,mtu; const char *name;};
struct tun_struct {struct net_device *dev; unsigned flags;};
struct tun_file {struct sk_honk_v1 honk_flow; int tx_ring;};
struct xdp_frame {void *data;unsigned len,headroom,metasize,mem_type,frame_sz,flags;};
struct page {int pp,compound,refcount,refs,pool;} pg={1,0,1,1,3};
struct sk_buff {
  u8 *head,*data,*sk_honk_idm_head;
  unsigned len,head_frag,pp_recycle,l4_hash,sw_hash,hash,tc_depth,
      cloned,shared,nonlinear,gso,zcopy,meta,vlan,decrypted,redirected,
      encapsulation,pfmemalloc,ip_summed,protocol,end,
      offload_fwd_mark,offload_l3_fwd_mark;
  int skb_iif;
};
static struct tun_file file;
static int init_ns=1,admin=1,board=1,live=1,full,fail_push,early,delivered,recycled;
static u8 area[PAGE_SIZE] __attribute__((aligned(PAGE_SIZE)));
static struct tun_file *tun_zx279133_queue(struct net_device *dev){return live?&file:NULL;}
static int memchr_inv(const void *p,int c,size_t n){
  for(size_t i=0;i<n;++i) if(((const u8 *)p)[i]!=c)return 1;
  return 0;
}
static u16 get_unaligned_be16(const u8 *p){return p[0]*256+p[1];}
static u32 get_unaligned_be32(const u8 *p){return ((u32)get_unaligned_be16(p)<<16)|get_unaligned_be16(p+2);}
static u32 csum_partial(const u8 *p,unsigned n,u32 v){
  while(n>1){v+=get_unaligned_be16(p);n-=2;p+=2;}
  return v+(n?256U*p[0]:0U);
}
static u16 fold(u32 v){while(v>>16)v=(v&65535)+(v>>16);return ~v;}
static u16 ip_compute_csum(const u8 *p,unsigned n){return fold(csum_partial(p,n,0));}
static u16 csum_tcpudp_magic(u32 src,u32 dst,unsigned n,unsigned proto,u32 sum){
  return fold(csum_partial((u8 *)&src,4,csum_partial((u8 *)&dst,4,n+proto+sum)));
}
static void putref(void){assert(pg.refs>0);if(!--pg.refs)recycled++;}
static void xdp_return_frame(struct xdp_frame *f){assert(f->mem_type==MEM_TYPE_PAGE_POOL);putref();}
static int __ptr_ring_produce(int *r,struct xdp_frame *f){
  assert(pg.refs==2 && f->data==area+398 && f->metasize==0 && !f->flags);
  if(fail_push)return -ENOSPC;
  ++delivered;
  if(early)xdp_return_frame(f);
  return 0;
}
"""
HARNESS = r"""
static void mark(struct sk_buff *skb, unsigned queue, u32 hash_flags, int onu_meta,
                 int xsk, int replacement, int lan_dsa_active, int pool) {
  int lan_source=1,rx_ndev=2,zx279133_idm_rx_frame_offset=128;
  struct {int lan_ndev;} nic={2},*eth=&nic;
  struct {int xsk;} buffer={xsk};
  struct page *page=&pg;
  /*RX*/
}
static void put16(u8 *p,u16 n){p[0]=n>>8;p[1]=n;}
static void pkt(u8 *p,struct sk_honk_v1 f,u32 n){
  memset(p,0,n);p[0]=0x45;p[8]=63;p[9]=17;put16(p+2,n);
  memcpy(p+12,&f,12);put16(p+24,n-20);p[n-1]=17;
  put16(p+10,ip_compute_csum(p,20));
  u16 u=csum_tcpudp_magic(f.src,f.dst,n-20,17,csum_partial(p+20,n-20,0));
  put16(p+26,u?u:65535);
}
int main(void){
  struct net_device dev={11,1500,"skhonk0"};
  struct tun_struct tun={&dev,IFF_TUN|IFF_NO_PI};
  struct sk_honk_v1 f={inet_addr("192.168.1.10"),inet_addr("1.1.1.1"),htons(45123),htons(443),11};
  struct sk_honk_v1 zero={0}, bad;
  struct sk_buff s={.head=area,.data=area+398,.len=1228,.head_frag=1,.pp_recycle=1,
     .l4_hash=1,.hash=16,.skb_iif=5,.protocol=htons(ETH_P_IP),.end=SKB_WITH_OVERHEAD(PAGE_SIZE)};
  assert(SK_HONK_SET==0x4010b761UL);
  board=0;assert(tun_sk_honk_set(&tun,&file,&f)==-EINVAL);board=1;
  admin=0;assert(tun_sk_honk_set(&tun,&file,&f)==-EPERM);admin=1;
  init_ns=0;assert(tun_sk_honk_set(&tun,&file,&f)==-EPERM);init_ns=1;
  dev.name="skhret0";assert(tun_sk_honk_set(&tun,&file,&f)==-EINVAL);dev.name="skhonk0";
  bad=f;bad.ifindex++;assert(tun_sk_honk_set(&tun,&file,&bad)==-EINVAL);
  bad=f;bad.dport=htons(53);assert(!tun_sk_honk_valid(&bad));
  bad=f;bad.dst=inet_addr("198.18.254.1");assert(!tun_sk_honk_valid(&bad));
  live=0;assert(tun_sk_honk_set(&tun,&file,&f)==-ENODEV);live=1;
  assert(tun_sk_honk_set(&tun,&file,&f)==0);
  assert(tun_sk_honk_set(&tun,&file,&f)==-EBUSY);
  mark(&s,7,BIT(31),1,0,1,1,3);mark(&s,8,BIT(31),1,0,1,1,3);
  mark(&s,1,BIT(31)|BIT(30),1,0,1,1,3);mark(&s,1,BIT(31),0,0,1,1,3);
  mark(&s,1,BIT(31),1,1,1,1,3);mark(&s,1,BIT(31),1,0,0,1,3);
  mark(&s,1,BIT(31),1,0,1,0,3);mark(&s,1,BIT(31),1,0,1,1,4);
  assert(!s.sk_honk_idm_head);
  mark(&s,1,BIT(31),1,0,1,1,3);assert(s.sk_honk_idm_head==area);
  for(unsigned n=29;n<=1500;n++){
    pkt(s.data,f,n); assert(tun_sk_honk_packet(&f,s.data,n));
    assert(!tun_sk_honk_packet(&f,s.data,n-1));
    s.data[n-1]^=1;assert(!tun_sk_honk_packet(&f,s.data,n));
  }
  pkt(s.data,f,s.len);
  bad=(struct sk_honk_v1){f.dst,f.src,f.dport,f.sport,f.ifindex};
  assert(!tun_sk_honk_packet(&bad,s.data,s.len));
  bad=f;bad.sport=htons(41003);assert(!tun_sk_honk_packet(&bad,s.data,s.len));
  for(unsigned i=0;i<28;i++){
    s.data[i]^=1;assert(!tun_sk_honk_packet(&f,s.data,s.len));s.data[i]^=1;
  }
  u8 before[PAGE_SIZE];memcpy(before,area,sizeof area);
#define FALL(field,val) do { __typeof__(field) old=(field); (field)=(val); \
  assert(!tun_sk_honk_queue(&tun,&file,&s)); assert(!memcmp(before,area,sizeof area)); \
  assert(!delivered && !recycled); (field)=old; } while(0)
  FALL(s.cloned,1); FALL(s.shared,1); FALL(s.nonlinear,1); FALL(s.gso,1);
  FALL(s.sw_hash,1); FALL(s.l4_hash,0); FALL(s.ip_summed,CHECKSUM_PARTIAL);
  FALL(s.offload_fwd_mark,1); FALL(s.offload_l3_fwd_mark,1); FALL(s.redirected,1);
  FALL(s.decrypted,1); FALL(s.sk_honk_idm_head,area+4); FALL(s.vlan,1);
  FALL(pg.pp,0);FALL(pg.compound,1);FALL(pg.refcount,2);FALL(pg.refs,2);
  FALL(tun.flags,IFF_TUN|IFF_NO_PI|IFF_VNET_HDR);FALL(dev.mtu,1400);FALL(dev.ifindex,10);
  FALL(live,0);FALL(full,1);FALL(fail_push,1);assert(pg.refs==1);
  assert(!tun_sk_honk_set(&tun,&file,&zero));
  assert(!tun_sk_honk_queue(&tun,&file,&s));
  assert(!tun_sk_honk_set(&tun,&file,&f));
  for(early=0;early<=1;early++){
    pg.refs=1;delivered=recycled=0;
    assert(tun_sk_honk_queue(&tun,&file,&s));
    assert(delivered==1 && !recycled && pg.refs==(early?1:2));
    assert(!memcmp(before+398,s.data,s.len));
    putref(); /* consume original skb */
    if(!early)xdp_return_frame((void *)area);
    assert(recycled==1 && !pg.refs);
  }
  puts("PASS: exact fd admission, IDM metadata, 1472 UDP sizes, both release orders, untouched fallback");
}
"""

if __name__ == "__main__":
    unittest.main()
