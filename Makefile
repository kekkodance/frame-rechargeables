CC ?= gcc
HOST_ARCH := $(shell uname -m 2>/dev/null)
ifeq ($(HOST_ARCH),aarch64)
AARCH64_CC ?= $(CC)
else
AARCH64_CC ?= aarch64-linux-gnu-gcc
endif

COMMON_CFLAGS := -Os -flto -Wall -Wextra -Werror -fPIC -fvisibility=hidden \
	-ffunction-sections -fdata-sections
CFLAGS ?= $(COMMON_CFLAGS)
AARCH64_CPU_FLAG := $(shell $(AARCH64_CC) -mcpu=cortex-a720+nosve -x c -c /dev/null -o /dev/null 2>/dev/null && echo -mcpu=cortex-a720+nosve || echo -march=armv8.2-a)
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
	zig cc -target aarch64-linux-gnu.2.17 $(COMMON_CFLAGS) -march=armv8.2-a -o dist/libframe_rechargeables.so driver/frame_rechargeables.c $(LDFLAGS)
	cd ui && cargo build --release --target aarch64-unknown-linux-musl
	cp ui/target/aarch64-unknown-linux-musl/release/frame-rechargeables-ui dist/frame-rechargeables-ui

test:
	sh -n install.sh
	sh -n uninstall.sh
	if command -v node >/dev/null 2>&1; then node --check ui/inject.js; fi
	tmp_dir="$$(mktemp -d)" && trap 'rm -rf "$$tmp_dir"' EXIT && \
		$(CC) $(CFLAGS) -o "$$tmp_dir/libframe_rechargeables.so" driver/frame_rechargeables.c $(LDFLAGS) && \
		$(CC) -O1 -Wall -Wextra -Werror -o "$$tmp_dir/test_driver" driver/test_driver.c -lpthread -ldl -lm && \
		"$$tmp_dir/test_driver" && \
		printf '#define _GNU_SOURCE\n#include <dlfcn.h>\nvoid *lookup_malloc(void){return dlsym(RTLD_NEXT,"malloc");}\n' > "$$tmp_dir/plugin.c" && \
		$(CC) -O1 -fPIC -shared -o "$$tmp_dir/libplugin.so" "$$tmp_dir/plugin.c" -ldl && \
		printf '#include <stddef.h>\nvoid *malloc(size_t n){(void)n;return (void *)0x1;}\n' > "$$tmp_dir/local_shadow.c" && \
		$(CC) -O1 -fPIC -shared -o "$$tmp_dir/liblocal_shadow.so" "$$tmp_dir/local_shadow.c" && \
		printf '#include <assert.h>\n#include <dlfcn.h>\n#include <stdlib.h>\nint main(int c,char **v){assert(c==3);void *h=dlopen(v[1],RTLD_LAZY|RTLD_LOCAL);assert(h);void *s=dlopen(v[2],RTLD_LAZY|RTLD_LOCAL);assert(s);void *(*fn)(void)=(void *(*)(void))dlsym(h,"lookup_malloc");assert(fn);void *(*m)(size_t)=(void *(*)(size_t))fn();assert(m);void *p=m(16);assert(p && p!=(void *)0x1);free(p);dlclose(s);dlclose(h);return 0;}\n' > "$$tmp_dir/rtld_test.c" && \
		$(CC) -O1 -Wall -Wextra -Werror -o "$$tmp_dir/rtld_test" "$$tmp_dir/rtld_test.c" -ldl && \
		LD_PRELOAD="$$tmp_dir/libframe_rechargeables.so" "$$tmp_dir/rtld_test" "$$tmp_dir/libplugin.so" "$$tmp_dir/liblocal_shadow.so" && \
		printf 'int target_fn(void){return 100;}\n' > "$$tmp_dir/base.c" && \
		$(CC) -O1 -fPIC -shared -o "$$tmp_dir/libbase.so" "$$tmp_dir/base.c" && \
		printf '#define _GNU_SOURCE\n#include <dlfcn.h>\nint target_fn(void){int (*next)(void)=(int (*)(void))dlsym(RTLD_NEXT,"target_fn");return next?next()+10:-1;}\nint term_fn(void){int (*next)(void)=(int (*)(void))dlsym(RTLD_NEXT,"term_fn");return next?next()+10:10;}\n' > "$$tmp_dir/hook_a.c" && \
		$(CC) -O1 -fPIC -shared -o "$$tmp_dir/libhook_a.so" "$$tmp_dir/hook_a.c" -ldl && \
		printf '#define _GNU_SOURCE\n#include <dlfcn.h>\nint target_fn(void){int (*next)(void)=(int (*)(void))dlsym(RTLD_NEXT,"target_fn");return next?next()+1:-2;}\nint term_fn(void){int (*next)(void)=(int (*)(void))dlsym(RTLD_NEXT,"term_fn");return next?next()+1:1;}\n' > "$$tmp_dir/hook_b.c" && \
		$(CC) -O1 -fPIC -shared -o "$$tmp_dir/libhook_b.so" "$$tmp_dir/hook_b.c" -ldl && \
		printf '#define _GNU_SOURCE\n#include <assert.h>\n#include <dlfcn.h>\nint target_fn(void);\nint main(void){assert(target_fn()==111);int (*tf)(void)=(int (*)(void))dlsym(RTLD_DEFAULT,"term_fn");assert(tf && tf()==11);return 0;}\n' > "$$tmp_dir/chain_test.c" && \
		$(CC) -O1 -Wall -Wextra -Werror -o "$$tmp_dir/chain_test" "$$tmp_dir/chain_test.c" -L"$$tmp_dir" -lbase -Wl,-rpath,"$$tmp_dir" -ldl && \
		LD_PRELOAD="$$tmp_dir/libframe_rechargeables.so:$$tmp_dir/libhook_a.so:$$tmp_dir/libhook_b.so" "$$tmp_dir/chain_test"
	cd ui && cargo clippy --all-targets -- -D warnings
	cd ui && cargo test

clean:
	rm -rf dist
	cd ui && cargo clean
