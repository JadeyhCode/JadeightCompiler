// j8rt_ffi.c — AOT 产物的 DL_REG / DL_CALL 运行时（libffi 动态注册/调用）
// 只有模块用到 DL_REG/DL_CALL 时 j8c 才会把它和 -lffi 一起链接进来；
// 不用动态注册的程序只依赖 j8rt.c（无 libffi 依赖）。
#include <ffi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
