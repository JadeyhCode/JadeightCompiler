# Jadeight 标准库（FFI 绑定）

`stdlib/` 存放 **Jadeight 系列标准库** 的原生 FFI 绑定实现；J8 侧的头文件由
`src/driver.cpp` 的 `kBuiltin` 内置注入，`#include <jadure.h>` / `#include <tvg.h>`
无需真实文件。

## 已纳入的库

| 头文件 | 实现 | 绑定库 | 说明 |
|---|---|---|---|
| `<jadure.h>` | `stdlib/jadure_ffi.cpp` + `../Jadure/jadure.cpp` | `libj8std` | Jadure v2 图像编解码器（编码/解码光栅、命令图像句柄） |
| `<tvg.h>` | `../TinyVG/c/src/tvg.c` | `libj8std` | TinyVG（C 版）矢量渲染器（`tvg_render` / `tvg_image_free`） |

> JIF 是旧版 Jadure（v0.1 规范），已由 Jadure v2 取代（v2 可读 v1 文件），因此不再单独纳入。

## 构建产物

`cmake --build build --target j8c j8run` 会顺带构建：

- `build/libj8std.so` —— 解释器/JIT（`j8run`）动态加载；
- `build/libj8std.a` —— AOT（`j8c --aot`）静态链接（会额外链 `-lstdc++ -lz`）。

CMake 会从 `../Jadure` 与 `../TinyVG/c/src` 直接编译源码；两端任一目录缺失会导致
配置/构建失败。

## 使用方式

```c
#include <tvg.h>

void main() {
    tvg_image img;
    img.pixels = 0; img.width = 0; img.height = 0;   // 失败时 tvg_image_free 需要合法指针
    i32 rc = tvg_render(data, len, 0, 0, 1, &img);
    print(rc); print(img.width); print(img.height);
    tvg_image_free(&img);
}
```

```c
#include <jadure.h>

void main() {
    u64 len = 0;
    ptr bytes = jadure_encode_raster(rgb, 8, 8, 8 * 3, &len);
    i32 w = 0, h = 0;
    ptr argb = jadure_decode_argb(bytes, len, &w, &h);
    // ... 用完后：
    jadure_free_buffer(bytes);
    jadure_free_buffer(argb);
}
```

- **解释器 / JIT**：`j8c prog.j8 -o prog.bc -O2` 会同时在 `prog.bc` 旁写出
  `prog.bc.externs`（外部函数清单侧车）；`j8run prog.bc` 自动读取该清单并自动
  `dlopen` 标准库 `libj8std.so`，**不需要** `--externs` / `--lib`。
  也可显式 `-emit-externs f.txt` 再 `j8run --externs f.txt --lib build/libj8std.so`。
- **AOT**：`j8c prog.j8 --aot -o prog` 在程序引用 `jadure_*` / `tvg_*` extern 时
  自动链接 `libj8std.a`。
- **C 版解释器（`jadeightc`）**：同样自动读取 `<bc>.externs` 并尝试加载
  `libj8std.so`（`J8_STDLIB_LIB` 环境变量可覆盖路径）。

## J8 侧 API 一览

### `<jadure.h>`（颜色统一为 `0xAARRGGBB`）

| extern | 说明 |
|---|---|
| `ptr jadure_encode_raster(ptr rgb, i32 w, i32 h, u64 stride, ptr out_len)` | 自上而下 RGB888 编码为 Jadure v2，返回 malloc 缓冲（`out_len` 写长度） |
| `ptr jadure_decode_argb(ptr data, u64 size, ptr out_w, ptr out_h)` | 解码为 `0xAARRGGBB` 像素（row 0 = y0），返回 malloc 缓冲 |
| `i32 jadure_is_jadure(ptr data, u64 size)` | 是否 Jadure 文件 |
| `ptr jadure_image_new(i32 w, i32 h, u32 bg_argb)` | 新建命令图像句柄 |
| `void jadure_image_free(ptr img)` | 释放句柄 |
| `void jadure_image_fill_rect(ptr img, i32 x0, i32 y0, i32 w, i32 h, u32 argb)` | 填充矩形 |
| `void jadure_image_set_pixel(ptr img, i32 x, i32 y, u32 argb)` | 设置像素 |
| `void jadure_image_draw_line(ptr img, i32 x0, i32 y0, i32 x1, i32 y1, u32 argb)` | 折线（按格式的分段点组存储，只画起点/路径点） |
| `ptr jadure_image_encode(ptr img, ptr out_len)` | 命令图像编码为 Jadure 字节流 |
| `ptr jadure_image_rasterize(ptr img, ptr out_w, ptr out_h)` | 命令图像栅格化为 ARGB 像素 |
| `ptr jadure_decode_image(ptr data, u64 size)` | 解码为命令图像句柄 |
| `ptr jadure_last_error()` | 最近一次失败的错误串（线程局部，C 字符串） |
| `void jadure_free_buffer(ptr p)` | 释放上面返回的 malloc 缓冲 |

返回指针的函数失败时返回 0，错误信息见 `jadure_last_error()`。

### `<tvg.h>`

| 符号 | 说明 |
|---|---|
| `typedef struct { u8* pixels; u32 width; u32 height; } tvg_image;` | 与 C 侧 `tvg_image` 布局一致（16 字节） |
| `i32 tvg_render(ptr data, u64 len, u32 width, u32 height, u32 super_scale, ptr out)` | 渲染 `.tvg` 到 RGBA 图像；`width/height` 为 0 表示用文件头尺寸；返回 0（`TVG_OK`）成功 |
| `void tvg_image_free(ptr image)` | 释放 `tvg_image` 的像素缓冲 |

`tvg_render` 失败时不会写 `out`；调用前请把 `tvg_image` 的三个字段清零，否则
`tvg_image_free` 会释放未初始化的指针。

## 回归测试

- `tests/t49_tvg.j8` —— 内嵌 `shield-8.tvg`，覆盖 5 组尺寸/超采样与错误路径；
  校验和与 C 参考实现一致。
- `tests/t50_jadure.j8` —— 光栅编码/解码往返、命令图像句柄 API、错误路径；
  数值与 `../Jadure/jadure.cpp` 的 C++ 参考实现一致。
