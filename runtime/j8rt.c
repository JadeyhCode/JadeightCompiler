// j8rt.c — AOT 产物的小运行时（由 j8c --aot 链接进来）
//
// 只做三件事：COUT 的打印语义（必须与 VM 逐字节一致）、堆分配、动态链接。
// 其余全部由 AOT 生成的本地代码完成。
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <setjmp.h>
#include <ffi.h>

void j8_print(int td, unsigned long long v) {
    switch (td) {
        case 0:   // u8：只输出字符（换行由 print 之后的 COUT 补）
        case 4:   // i8：同上
            putchar((int)(v & 0xFF));
            break;
        case 1:   // u16
        case 2:   // u32
        case 3:   // u64
            printf("%llu", v);
            break;
        case 5:   // i16
        case 6:   // i32
        case 7:   // i64
            printf("%lld", (long long)v);
            break;
        case 10: {  // f32：低 32 位是 IEEE-754 位模式
            unsigned int bits = (unsigned int)(v & 0xFFFFFFFFu);
            float f;
            memcpy(&f, &bits, sizeof f);
            printf("%g\n", (double)f);
            break;
        }
        case 11: {  // f64
            double d;
            memcpy(&d, &v, sizeof d);
            printf("%g\n", d);
            break;
        }
        default:
            fprintf(stderr, "j8rt: COUT 不支持的类型 td=%d\n", td);
            abort();
    }
}

void *j8_alloc(unsigned long long n) {
    void *p = malloc(n ? (size_t)n : 1);
    if (!p) {
        fprintf(stderr, "j8rt: 内存不足（%llu 字节）\n", n);
        abort();
    }
    return p;
}

void j8_free(void *p) { free(p); }

void j8_memcpy(unsigned long long dst, unsigned long long src, unsigned long long n) {
    if (n) memcpy((void *)dst, (const void *)src, (size_t)n);
}

void *j8_dlopen(const char *path, int flags) { return dlopen(path, flags); }
void *j8_dlsym(void *h, const char *name) { return dlsym(h, name); }


/* 帧地址逃逸屏障：阻止 LLVM 把经指针间接读取的帧内存储当死代码消除 */
void j8_keep(void* p) { (void)p; }

/* ---------------- SPMD 线程运行时（与 VM 的 --threads N 语义一致） ---------------- */
static _Thread_local int j8_tid_ = 0;
static void (*j8_entry_)(void*, void*);
static unsigned char* j8_shared_;
#define J8_SHARED_BYTES (1u << 16)

unsigned int tid(void) { return (unsigned int)j8_tid_; }
unsigned long long shared_buf(void) { return (unsigned long long)j8_shared_; }

static void* j8_worker(void* arg) {
    j8_tid_ = (int)(long)arg;
    unsigned char buf[2048];
    j8_entry_(buf, buf);
    return 0;
}

/* n<=0：读环境变量 J8_THREADS（默认 1） */
void j8_run(int n, void* fn) {
    j8_entry_ = (void (*)(void*, void*))fn;
    if (!j8_shared_) j8_shared_ = (unsigned char*)calloc(1, J8_SHARED_BYTES);
    if (n <= 0) {
        const char* e = getenv("J8_THREADS");
        n = (e && *e) ? atoi(e) : 1;
    }
    if (n <= 1) { j8_worker(0); return; }
    if (n > 64) n = 64;
    pthread_t th[64];
    int m = 0;
    for (int i = 0; i < n; ++i)
        if (pthread_create(&th[i], 0, j8_worker, (void*)(long)i) == 0) ++m;
        else break;
    for (int i = 0; i < m; ++i) pthread_join(th[i], 0);
}

/* ---------------- try/catch（setjmp/longjmp，形态与 VM 的 handler 栈一致） ---------------- */
#define J8_MAX_HANDLERS 64
static _Thread_local jmp_buf j8_hbuf[J8_MAX_HANDLERS];
static _Thread_local int j8_hn = 0;

void* j8_try_push(void) {
    if (j8_hn >= J8_MAX_HANDLERS) {
        fprintf(stderr, "j8rt: try 嵌套超过 %d 层\n", J8_MAX_HANDLERS);
        abort();
    }
    return (void*)&j8_hbuf[j8_hn++];
}

void j8_try_end(void) {
    if (j8_hn > 0) --j8_hn;
}

/* 抛出：弹掉最内层处理器并跳回它的 _setjmp；无处理器 = 未捕获错误（与 VM 一致） */
void j8_throw(const char* msg) {
    if (j8_hn <= 0) {
        fprintf(stderr, "jadeight: uncaught error: %s\n", (msg && *msg) ? msg : "unknown error");
        exit(3);
    }
    --j8_hn;
    _longjmp(j8_hbuf[j8_hn], 1);
}


/* ---------------- DL_REG / DL_CALL：libffi 动态注册（与 VM 的 dlRegister 语义一致） ---------------- */
static ffi_type* j8_ffi_type(const char* t) {
    if (!t) return 0;
    if (strcmp(t, "u8") == 0 || strcmp(t, "i8") == 0) return &ffi_type_uint8;
    if (strcmp(t, "u16") == 0 || strcmp(t, "i16") == 0) return &ffi_type_uint16;
    if (strcmp(t, "u32") == 0 || strcmp(t, "i32") == 0) return &ffi_type_uint32;
    if (strcmp(t, "u64") == 0 || strcmp(t, "i64") == 0) return &ffi_type_uint64;
    if (strcmp(t, "f32") == 0) return &ffi_type_float;
    if (strcmp(t, "f64") == 0) return &ffi_type_double;
    if (strcmp(t, "ptr") == 0) return &ffi_type_pointer;
    if (strcmp(t, "void") == 0) return &ffi_type_void;
    return 0;
}

typedef struct { ffi_cif cif; ffi_type* atypes[32]; void* fn; } J8DynReg;
static J8DynReg j8_dyn[256];
static int j8_dyn_init = 0;

static int j8_parse_sig(const char* sig, ffi_type** rtype, ffi_type* atypes[32], unsigned* nargs) {
    *rtype = 0; *nargs = 0;
    if (!sig) return 1;
    const char* lp = strchr(sig, '(');
    size_t len = strlen(sig);
    if (!lp || len == 0 || sig[len - 1] != ')') return 1;
    char rbuf[16];
    size_t rlen = (size_t)(lp - sig);
    if (rlen >= sizeof rbuf) return 2;
    memcpy(rbuf, sig, rlen); rbuf[rlen] = 0;
    *rtype = j8_ffi_type(rbuf);
    if (!*rtype) return 2;
    const char* p = lp + 1;
    while (*p && *p != ')') {
        const char* c = strchr(p, ',');
        size_t alen = c ? (size_t)(c - p) : strlen(p) - (size_t)(strchr(p, ')') ? 0 : 0);
        if (!c) {
            const char* rp = strchr(p, ')');
            alen = rp ? (size_t)(rp - p) : strlen(p);
        }
        char abuf[16];
        if (alen >= sizeof abuf) return 2;
        memcpy(abuf, p, alen); abuf[alen] = 0;
        ffi_type* ft = j8_ffi_type(abuf);
        if (!ft) return 2;
        if (*nargs >= 32) return 2;
        atypes[(*nargs)++] = ft;
        if (!c) break;
        p = c + 1;
    }
    return 0;
}

int j8_dl_reg(void* fn, const char* sig) {
    if (!j8_dyn_init) { memset(j8_dyn, 0, sizeof j8_dyn); j8_dyn_init = 1; }
    if (!fn || !sig) return -1;
    ffi_type* rtype = 0; ffi_type* atypes[32]; unsigned nargs = 0;
    if (j8_parse_sig(sig, &rtype, atypes, &nargs) != 0) return -1;
    unsigned idx = 0;
    while (idx < 256 && j8_dyn[idx].cif.rtype != 0) ++idx;
    if (idx >= 256) return -1;
    for (unsigned i = 0; i < nargs; ++i) j8_dyn[idx].atypes[i] = atypes[i];
    if (ffi_prep_cif(&j8_dyn[idx].cif, FFI_DEFAULT_ABI, nargs, rtype, j8_dyn[idx].atypes) != FFI_OK) return -1;
    j8_dyn[idx].fn = fn;
    return (int)idx;
}

void j8_dl_call(int idx, void* argbase, void* ret) {
    if (idx < 0 || idx >= 256 || j8_dyn[idx].fn == 0) return;
    ffi_cif* cif = &j8_dyn[idx].cif;
    void* avalue[64];
    unsigned char* ap = (unsigned char*)argbase;
    for (unsigned i = 0; i < cif->nargs && i < 64; ++i) {
        avalue[i] = ap;
        ap += cif->arg_types[i]->size;
    }
    ffi_call(cif, FFI_FN(j8_dyn[idx].fn), ret, avalue);
}
