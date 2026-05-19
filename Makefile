PS5_PAYLOAD_SDK ?= /opt/ps5-payload-sdk
include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk

VERSION_TAG := $(shell git describe --abbrev=6 --dirty --always --tags 2>/dev/null || echo unknown)

# ---------------------------------------------------------------------------
# ShadowMount+ flags
# ---------------------------------------------------------------------------
CFLAGS := -O3 -flto=thin -DNDEBUG -ffunction-sections -fdata-sections -Wall -Wextra -Wstrict-prototypes -Wmissing-prototypes -Werror=strict-prototypes -Werror=missing-prototypes -D_BSD_SOURCE -std=gnu11 -Iinclude -Isrc
CFLAGS += -DSHADOWMOUNT_VERSION=\"$(VERSION_TAG)\"

# Linker
LDFLAGS := -flto=thin -Wl,--gc-sections

# ShadowMount+ libraries
LIBS := -lSceNotification -lSceSystemService -lSceUserService -lSceAppInstUtil -lsqlite3

# ---------------------------------------------------------------------------
# micromount flags  (minimal: no extra SCE libs besides UserService/AppInstUtil)
# ---------------------------------------------------------------------------
MM_CFLAGS := -O2 -DNDEBUG -ffunction-sections -fdata-sections -Wall -Wextra \
             -Wstrict-prototypes -Wmissing-prototypes \
             -Werror=strict-prototypes -Werror=missing-prototypes \
             -D_BSD_SOURCE -std=gnu11
MM_LIBS   := -lSceUserService -lSceAppInstUtil

# ---------------------------------------------------------------------------
# Shared kernel stub
# ---------------------------------------------------------------------------
PS5_SCE_STUBS_DIR ?= $(PS5_PAYLOAD_SDK)/src/sce_stubs
KERNEL_SYS_STUB_SO   := src/libkernel_sys_ext.so
KERNEL_SYS_STUB_SRCS := $(PS5_SCE_STUBS_DIR)/libkernel_sys.c src/libkernel_sys_ext.c

# ---------------------------------------------------------------------------
# ShadowMount+ sources
# ---------------------------------------------------------------------------
ASSET_SRCS := src/notify_icon_asset.c src/config_ini_example_asset.c
SRCS  := src/main.c $(wildcard src/sm_*.c) $(ASSET_SRCS)
OBJS  := $(SRCS:.c=.o)
HEADERS := $(wildcard include/*.h)

# ---------------------------------------------------------------------------
# micromount sources  (standalone – no sm_* dependencies)
# ---------------------------------------------------------------------------
MM_SRCS := src/micromount_main.c
MM_OBJS := $(MM_SRCS:.c=.o)

# ---------------------------------------------------------------------------
# Targets
# ---------------------------------------------------------------------------
all: shadowmountplus.elf micromount.elf

# Build ShadowMount+
shadowmountplus.elf: $(OBJS) $(KERNEL_SYS_STUB_SO)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(OBJS) $(KERNEL_SYS_STUB_SO) $(LIBS)
	$(PS5_PAYLOAD_SDK)/bin/prospero-strip --strip-all $@
	rm -f src/notify_icon_asset.c src/config_ini_example_asset.c

# Build micromount (separate compile rule – no Iinclude path needed)
src/micromount_main.o: src/micromount_main.c
	$(CC) $(MM_CFLAGS) -c -o $@ $<

micromount.elf: $(MM_OBJS) $(KERNEL_SYS_STUB_SO)
	$(CC) $(MM_CFLAGS) $(LDFLAGS) -o $@ $(MM_OBJS) $(KERNEL_SYS_STUB_SO) $(MM_LIBS)
	$(PS5_PAYLOAD_SDK)/bin/prospero-strip --strip-all $@

# Shared kernel stub
$(KERNEL_SYS_STUB_SO): $(KERNEL_SYS_STUB_SRCS)
	test -f "$(PS5_SCE_STUBS_DIR)/libkernel_sys.c"
	$(CC) -shared -Wl,-soname=libkernel_sys.sprx -o $@ $^

src/notify_icon_asset.c: smp_icon.png
	xxd -i $< > $@

src/config_ini_example_asset.c: config.ini.example
	xxd -i $< > $@

src/%.o: src/%.c $(HEADERS)
	$(CC) $(CFLAGS) -c -o $@ $<

clean:
	rm -f shadowmountplus.elf micromount.elf kill.elf src/*.o $(KERNEL_SYS_STUB_SO) \
	      src/notify_icon_asset.c src/config_ini_example_asset.c
