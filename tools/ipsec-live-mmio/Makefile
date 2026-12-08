obj-m := sk-ipsec-live-mmio.o
obj-m += sk-ipsec-crypto-smoke.o
obj-m += sk-ipsec-gcm-kat.o
obj-m += sk-ipsec-crypto-bench.o
KAT_CORE_DIR ?= $(src)/../../kernel-overlays-73/drivers/crypto
ccflags-y += -I$(KAT_CORE_DIR)
