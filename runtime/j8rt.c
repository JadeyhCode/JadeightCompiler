// j8rt.c — AOT 产物的小运行时（由 j8c --aot 链接进来）
//
// 只做三件事：COUT 的打印语义（必须与 VM 逐字节一致）、堆分配、动态链接。
// 其余全部由 AOT 生成的本地代码完成。
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void j8_print(int td, unsigned long long v) {
    switch (td) {
        case 0:   // u8：字符 + 换行（VM 的 COUT 对 1 字节一律当字符）
        case 4:   // i8：同上（VM 的 withIntType 对 sizeof==1 走 char 分支）
            putchar((int)(v & 0xFF));
            putchar('\n');
            break;
        case 1:   // u16
        case 2:   // u32
        case 3:   // u64
            printf("%llu\n", v);
            break;
        case 5:   // i16
        case 6:   // i32
        case 7:   // i64
            printf("%lld\n", (long long)v);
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

