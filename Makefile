CC ?= gcc
AARCH64_CC ?= aarch64-linux-gnu-gcc

COMMON_CFLAGS := -Os -flto -Wall -Wextra -Werror -fPIC -fvisibility=hidden \
	-ffunction-sections -fdata-sections
CFLAGS ?= $(COMMON_CFLAGS)
AARCH64_CPU_FLAG := $(shell $(AARCH64_CC) -mcpu=cortex-a720 -x c -c /dev/null -o /dev/null 2>/dev/null && echo -mcpu=cortex-a720 || echo -march=armv9-a)
AARCH64_CFLAGS := $(COMMON_CFLAGS) $(AARCH64_CPU_FLAG)
LDFLAGS ?= -shared -Wl,--as-needed -Wl,--gc-sections -Wl,-O1 -Wl,-z,max-page-size=4096 -Wl,--strip-all -lpthread -ldl -lm

.PHONY: all aarch64 aarch64-driver aarch64-ui aarch64-zig test clean

all: dist/libframe_rechargeables.so dist/frame-rechargeables-ui

dist:
	mkdir -p dist

dist/libframe_rechargeables.so: driver/frame_rechargeables.c | dist
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

dist/frame-rechargeables-ui: ui/Cargo.toml ui/src/main.rs ui/inject.js | dist
	cd ui && cargo build --release
	cp ui/target/release/frame-rechargeables-ui $@

aarch64: aarch64-driver aarch64-ui

aarch64-driver: | dist
	$(AARCH64_CC) $(AARCH64_CFLAGS) -o dist/libframe_rechargeables.so driver/frame_rechargeables.c $(LDFLAGS)

aarch64-ui: | dist
	cd ui && cargo build --release --target aarch64-unknown-linux-musl
	cp ui/target/aarch64-unknown-linux-musl/release/frame-rechargeables-ui dist/frame-rechargeables-ui

aarch64-zig: | dist
	zig cc -target aarch64-linux-gnu.2.17 $(COMMON_CFLAGS) -mcpu=cortex-a720 -o dist/libframe_rechargeables.so driver/frame_rechargeables.c $(LDFLAGS)
	cd ui && cargo build --release --target aarch64-unknown-linux-musl
	cp ui/target/aarch64-unknown-linux-musl/release/frame-rechargeables-ui dist/frame-rechargeables-ui

test:
	sh -n install.sh
	sh -n uninstall.sh
	if command -v node >/dev/null 2>&1; then node --check ui/inject.js; fi
	tmp_so="$$(mktemp)" && $(CC) $(CFLAGS) -o "$$tmp_so" driver/frame_rechargeables.c $(LDFLAGS) && rm -f "$$tmp_so"
	tmp_test="$$(mktemp)" && $(CC) -O1 -Wall -Wextra -Werror -o "$$tmp_test" driver/test_driver.c -lpthread -ldl -lm && "$$tmp_test" && rm -f "$$tmp_test"
	cd ui && cargo clippy --all-targets -- -D warnings
	cd ui && cargo test

clean:
	rm -rf dist
	cd ui && cargo clean
