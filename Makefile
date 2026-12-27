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
LDFLAGS ?= -shared -Wl,--version-script=driver/dlsym.map -Wl,--as-needed -Wl,--gc-sections -Wl,-O1 -Wl,-z,max-page-size=4096 -Wl,--strip-all -lpthread -ldl -lm

.PHONY: all aarch64 aarch64-driver aarch64-ui aarch64-zig test clean

all: dist/libframe_rechargeables.so dist/frame-rechargeables-ui

dist:
	mkdir -p dist

dist/libframe_rechargeables.so: driver/frame_rechargeables.c driver/dlsym.map | dist
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

dist/frame-rechargeables-ui: ui/Cargo.toml ui/Cargo.lock ui/.cargo/config.toml ui/src/main.rs ui/inject.js | dist
	cd ui && cargo build --locked --release
	cp ui/target/release/frame-rechargeables-ui $@

aarch64: aarch64-driver aarch64-ui

aarch64-driver: | dist
	$(AARCH64_CC) $(AARCH64_CFLAGS) -o dist/libframe_rechargeables.so driver/frame_rechargeables.c $(LDFLAGS)

aarch64-ui: | dist
	cd ui && cargo build --locked --release --target aarch64-unknown-linux-musl
	cp ui/target/aarch64-unknown-linux-musl/release/frame-rechargeables-ui dist/frame-rechargeables-ui

aarch64-zig: | dist
	zig cc -target aarch64-linux-gnu.2.17 $(COMMON_CFLAGS) -march=armv8.2-a -o dist/libframe_rechargeables.so driver/frame_rechargeables.c $(LDFLAGS)
	cd ui && cargo build --locked --release --target aarch64-unknown-linux-musl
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
		LD_PRELOAD="$$tmp_dir/libframe_rechargeables.so:$$tmp_dir/libhook_a.so:$$tmp_dir/libhook_b.so" "$$tmp_dir/chain_test" && \
		LD_PRELOAD="$$tmp_dir/libhook_a.so:$$tmp_dir/libframe_rechargeables.so:$$tmp_dir/libhook_b.so" "$$tmp_dir/chain_test" && \
		LD_PRELOAD="$$tmp_dir/libhook_a.so:$$tmp_dir/libhook_b.so:$$tmp_dir/libframe_rechargeables.so" "$$tmp_dir/chain_test" && \
		printf 'int local_dep_fn(void){return 42;}\nint wrap_fn(void){return 42;}\n' > "$$tmp_dir/local_dep.c" && \
		$(CC) -O1 -fPIC -shared -o "$$tmp_dir/liblocal_dep.so" "$$tmp_dir/local_dep.c" && \
		printf '#define _GNU_SOURCE\n#include <dlfcn.h>\n#include <stddef.h>\nint call_dep_next(void){int (*fn)(void)=(int (*)(void))dlsym(RTLD_NEXT,"local_dep_fn");return fn?fn():-1;}\nint call_dep_default(void){int (*fn)(void)=(int (*)(void))dlsym(RTLD_DEFAULT,"local_dep_fn");return fn?fn():-1;}\nint wrap_fn(void){int (*fn)(void)=(int (*)(void))dlsym(RTLD_NEXT,"wrap_fn");return fn?fn()+1:-1;}\nint check_missing_err(void){(void)dlerror();void *p=dlsym(RTLD_NEXT,"definitely_missing_sym_xyz");const char *e=dlerror();return p==NULL && e!=NULL;}\n' > "$$tmp_dir/local_caller.c" && \
		$(CC) -O1 -fPIC -shared -o "$$tmp_dir/liblocal_caller.so" "$$tmp_dir/local_caller.c" -L"$$tmp_dir" -Wl,--no-as-needed -llocal_dep -Wl,--as-needed -Wl,-rpath,"$$tmp_dir" -ldl && \
		printf '#define _GNU_SOURCE\n#include <dlfcn.h>\nint g_chain_fn(void){int (*next)(void)=(int (*)(void))dlsym(RTLD_NEXT,"g_chain_fn");return next?next()+10:10;}\n' > "$$tmp_dir/g1.c" && \
		$(CC) -O1 -fPIC -shared -o "$$tmp_dir/libg1.so" "$$tmp_dir/g1.c" -ldl && \
		printf '#define _GNU_SOURCE\n#include <dlfcn.h>\nint g_chain_fn(void){int (*next)(void)=(int (*)(void))dlsym(RTLD_NEXT,"g_chain_fn");return next?next()+1:1;}\n' > "$$tmp_dir/g2.c" && \
		$(CC) -O1 -fPIC -shared -o "$$tmp_dir/libg2.so" "$$tmp_dir/g2.c" -ldl && \
		printf 'int g_chain_fn(void){return 999;}\n' > "$$tmp_dir/g_local_shadow.c" && \
		$(CC) -O1 -fPIC -shared -o "$$tmp_dir/libg_local_shadow.so" "$$tmp_dir/g_local_shadow.c" && \
		printf '#include <assert.h>\n#include <dlfcn.h>\n#include <stdio.h>\nint main(int c,char **v){assert(c==5);void *h=dlopen(v[1],RTLD_LAZY|RTLD_LOCAL);assert(h);int (*fn)(void)=(int (*)(void))dlsym(h,"call_dep_next");assert(fn && fn()==42);int (*df)(void)=(int (*)(void))dlsym(h,"call_dep_default");assert(df && df()==42);int (*wf)(void)=(int (*)(void))dlsym(h,"wrap_fn");assert(wf && wf()==43);int (*me)(void)=(int (*)(void))dlsym(h,"check_missing_err");assert(me && me()==1);void *g1=dlopen(v[2],RTLD_LAZY|RTLD_GLOBAL);assert(g1);void *g2=dlopen(v[3],RTLD_LAZY|RTLD_GLOBAL);assert(g2);void *ls=dlopen(v[4],RTLD_LAZY|RTLD_LOCAL);assert(ls);int (*gf1)(void)=(int (*)(void))dlsym(g1,"g_chain_fn");int (*gf2)(void)=(int (*)(void))dlsym(g2,"g_chain_fn");assert(gf1 && gf2);int r2=gf2();assert(r2==1);int r1=gf1();assert(r1==10 || r1==11);printf("%%d,%%d\\n",r1,r2);dlclose(ls);dlclose(g2);dlclose(g1);dlclose(h);return 0;}\n' > "$$tmp_dir/local_dep_test.c" && \
		$(CC) -O1 -Wall -Wextra -Werror -o "$$tmp_dir/local_dep_test" "$$tmp_dir/local_dep_test.c" -ldl && \
		native_out="$$("$$tmp_dir/local_dep_test" "$$tmp_dir/liblocal_caller.so" "$$tmp_dir/libg1.so" "$$tmp_dir/libg2.so" "$$tmp_dir/libg_local_shadow.so")" && \
		preload_out="$$(LD_PRELOAD="$$tmp_dir/libframe_rechargeables.so" "$$tmp_dir/local_dep_test" "$$tmp_dir/liblocal_caller.so" "$$tmp_dir/libg1.so" "$$tmp_dir/libg2.so" "$$tmp_dir/libg_local_shadow.so")" && \
		test "$$native_out" = "$$preload_out" && \
		printf '#define _GNU_SOURCE\n#include <assert.h>\n#include <dlfcn.h>\n#include <string.h>\n#if defined(__aarch64__)\n#define LEGACY_VER "GLIBC_2.17"\n#else\n#define LEGACY_VER "GLIBC_2.2.5"\n#endif\nvoid *up_chain_dlsym(void *h,const char *s){void *(*n34)(void *,const char *)=(void *(*)(void *,const char *))dlvsym(RTLD_NEXT,"dlsym","GLIBC_2.34");void *(*nleg)(void *,const char *)=(void *(*)(void *,const char *))dlvsym(RTLD_NEXT,"dlsym",LEGACY_VER);Dl_info d34,dl;assert(n34 && dladdr((void *)n34,&d34) && d34.dli_fname && strstr(d34.dli_fname,"libframe_rechargeables.so")!=NULL);assert(nleg && dladdr((void *)nleg,&dl) && dl.dli_fname && strstr(dl.dli_fname,"libframe_rechargeables.so")!=NULL);return n34(h,s);}\n' > "$$tmp_dir/up_dlsym.c" && \
		$(CC) -O1 -fPIC -shared -o "$$tmp_dir/libup_dlsym.so" "$$tmp_dir/up_dlsym.c" -ldl && \
		printf '#define _GNU_SOURCE\n#include <assert.h>\n#include <dlfcn.h>\n#include <string.h>\n#if defined(__aarch64__)\n#define LEGACY_VER "GLIBC_2.17"\n#else\n#define LEGACY_VER "GLIBC_2.2.5"\n#endif\nint main(void){void *v34=dlvsym(RTLD_DEFAULT,"dlsym","GLIBC_2.34");Dl_info d34;assert(v34 && dladdr(v34,&d34) && d34.dli_fname && strstr(d34.dli_fname,"libframe_rechargeables.so")!=NULL);void *vl=dlvsym(RTLD_DEFAULT,"dlsym",LEGACY_VER);Dl_info dl;assert(vl && dladdr(vl,&dl) && dl.dli_fname && strstr(dl.dli_fname,"libframe_rechargeables.so")!=NULL);void *(*uc)(void *,const char *)=(void *(*)(void *,const char *))dlsym(RTLD_DEFAULT,"up_chain_dlsym");assert(uc && uc(RTLD_DEFAULT,"malloc")!=NULL);return 0;}\n' > "$$tmp_dir/ver_test.c" && \
		$(CC) -O1 -Wall -Wextra -Werror -o "$$tmp_dir/ver_test" "$$tmp_dir/ver_test.c" -ldl && \
		LD_PRELOAD="$$tmp_dir/libup_dlsym.so:$$tmp_dir/libframe_rechargeables.so" "$$tmp_dir/ver_test" && \
		printf '#include <assert.h>\n#include <stdlib.h>\n#include <string.h>\nint main(int c,char **v){const char *p=getenv("LD_PRELOAD");if(c==2&&strcmp(v[1],"empty")==0){assert(p==NULL);}else{assert(p!=NULL && strstr(p,"libframe_rechargeables.so")==NULL && strstr(p,"libbase.so")!=NULL);}return 0;}\n' > "$$tmp_dir/vrserver_strip.c" && \
		$(CC) -O1 -Wall -Wextra -Werror -o "$$tmp_dir/vrserver" "$$tmp_dir/vrserver_strip.c" && \
		LD_PRELOAD="$$tmp_dir/libframe_rechargeables.so" "$$tmp_dir/vrserver" empty && \
		LD_PRELOAD="$$tmp_dir/libframe_rechargeables.so:$$tmp_dir/libbase.so" "$$tmp_dir/vrserver" keep
	cd ui && cargo clippy --locked --all-targets -- -D warnings
	cd ui && cargo test --locked

clean:
	rm -rf dist
	cd ui && cargo clean
