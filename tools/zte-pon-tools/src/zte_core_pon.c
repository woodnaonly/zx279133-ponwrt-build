/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Lightweight multi-call dispatcher for SK-D840N standalone PON userspace
 * (zte-pond + zte-ponctl targeting /dev/zte-pon ABI v2, zero stock-JFFS2
 * wlan/usercfg partition dependencies).
 */
#include "zte_pond.h"

#include <stdio.h>
#include <string.h>

struct zte_pon_applet {
	const char *name;
	int (*entry)(int argc, char **argv);
};

static const struct zte_pon_applet g_applets[] = {
	{ "zte-pond",    zte_pond_main },
	{ "zte-pondctl", zte_pond_main },
	{ "pondctl",     zte_pond_main },
	{ "zte-ponctl",  zte_ponctl_main },
};

static const struct zte_pon_applet *find_applet(const char *name)
{
	size_t i;

	if (!name || !*name)
		return NULL;
	for (i = 0; i < sizeof(g_applets) / sizeof(g_applets[0]); i++) {
		if (strcmp(g_applets[i].name, name) == 0)
			return &g_applets[i];
	}
	return NULL;
}

static void print_usage(void)
{
	size_t i;

	fprintf(stderr, "Usage: zte-core <applet> [args...]\nAvailable applets:");
	for (i = 0; i < sizeof(g_applets) / sizeof(g_applets[0]); i++)
		fprintf(stderr, " %s", g_applets[i].name);
	fprintf(stderr, "\n");
}

int main(int argc, char **argv)
{
	const char *prog = (argc > 0 && argv[0]) ? strrchr(argv[0], '/') : NULL;
	const struct zte_pon_applet *ap;

	prog = prog ? (prog + 1) : ((argc > 0 && argv[0]) ? argv[0] : "zte-core");
	ap = find_applet(prog);
	if (ap)
		return ap->entry(argc, argv);

	if (strcmp(prog, "zte-core") == 0) {
		if (argc < 2 || strcmp(argv[1], "-h") == 0 ||
		    strcmp(argv[1], "--help") == 0) {
			print_usage();
			return (argc >= 2) ? 0 : 2;
		}
		if (strcmp(argv[1], "--list") == 0) {
			size_t i;

			for (i = 0; i < sizeof(g_applets) / sizeof(g_applets[0]); i++)
				printf("%s\n", g_applets[i].name);
			return 0;
		}
		ap = find_applet(argv[1]);
		if (ap)
			return ap->entry(argc - 1, argv + 1);
	}

	print_usage();
	return 2;
}
