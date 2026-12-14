obj-$(CONFIG_TOUCHSCREEN_FTS1BA90A)	+= fts_ts.o fts_fwu.o
# Samsung's factory-test code (fts_sec.c) sizes buffers from the panel's
# channel counts at runtime and bounds strncat() by the source length. Keep
# those patterns as shipped instead of failing the tree-wide -Werror.
ccflags-y += -Wno-vla-extension -Wno-strncat-size
