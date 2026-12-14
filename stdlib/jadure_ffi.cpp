// jadure_ffi.cpp — Jadeight 标准库：Jadure v2 图像编解码器的 C ABI（FFI）绑定
//
// J8 侧通过内置头 <jadure.h> 声明本文件导出的 extern "C" 函数；
// 原生实现由 ../Jadure/jadure.cpp 提供，构建成 libj8std.so / libj8std.a。
// 约定：
//   * 返回的缓冲区一律由 malloc 分配，调用方用 jadure_free_buffer 释放；
//   * 失败返回 NULL/0，错误信息用 jadure_last_error() 取（线程局部）；
//   * 颜色参数统一为 0xAARRGGBB（Jadure 的 argb 打包）。

#include "jadure.h"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <string>
#include <vector>

namespace {

thread_local std::string g_lastError;

void setError(const std::string& msg) { g_lastError = msg; }

void* dupBytes(const void* src, size_t n) {
    void* p = std::malloc(n ? n : 1);
    if (!p) { setError("out of memory"); return nullptr; }
    if (n) std::memcpy(p, src, n);
    return p;
}

template <typename F>
auto guarded(F&& f, decltype(f()) failValue) -> decltype(f()) {
    try {
        return f();
    } catch (const std::exception& e) {
        setError(e.what());
        return failValue;
    } catch (...) {
        setError("unknown error");
        return failValue;
    }
}

}  // namespace

extern "C" {

const char* jadure_last_error(void) {
    return g_lastError.c_str();
}

int32_t jadure_is_jadure(const uint8_t* data, uint64_t size) {
    return guarded([&]() -> int32_t {
        return jadure::isJadure(data, static_cast<size_t>(size)) ? 1 : 0;
    }, static_cast<int32_t>(0));
}

// 编码：rgb 为自上而下（row 0 = 顶行）的 RGB888 像素，stride 为行字节距（>= width*3）。
// 返回 malloc 的 Jadure 字节流；*out_len 写入长度。
void* jadure_encode_raster(const uint8_t* rgb, int32_t width, int32_t height,
                           uint64_t stride, uint64_t* out_len) {
    if (out_len) *out_len = 0;
    return guarded([&]() -> void* {
        std::vector<uint8_t> bytes = jadure::encodeRaster(
            rgb, static_cast<int>(width), static_cast<int>(height), static_cast<size_t>(stride));
        if (out_len) *out_len = static_cast<uint64_t>(bytes.size());
        return dupBytes(bytes.data(), bytes.size());
    }, static_cast<void*>(nullptr));
}

// 解码为 0xAARRGGBB 像素（row 0 = y = 0，底行）。*out_w/*out_h 写入尺寸。
void* jadure_decode_argb(const uint8_t* data, uint64_t size, int32_t* out_w, int32_t* out_h) {
    if (out_w) *out_w = 0;
    if (out_h) *out_h = 0;
    return guarded([&]() -> void* {
        jadure::Bitmap bm = jadure::decodeBitmap(data, static_cast<size_t>(size));
        if (out_w) *out_w = static_cast<int32_t>(bm.width);
        if (out_h) *out_h = static_cast<int32_t>(bm.height);
        return dupBytes(bm.argb.data(), bm.argb.size() * sizeof(uint32_t));
    }, static_cast<void*>(nullptr));
}

// ---- 命令图像（Image 句柄）----

void* jadure_image_new(int32_t width, int32_t height, uint32_t background_argb) {
    return guarded([&]() -> void* {
        return static_cast<void*>(new jadure::Image(
            static_cast<int>(width), static_cast<int>(height), jadure::fromArgb(background_argb)));
    }, static_cast<void*>(nullptr));
}

void jadure_image_free(void* image) {
    delete static_cast<jadure::Image*>(image);
}

void jadure_image_fill_rect(void* image, int32_t x0, int32_t y0, int32_t width, int32_t height,
                            uint32_t color_argb) {
    if (!image) { setError("null image"); return; }
    guarded([&]() -> int {
        static_cast<jadure::Image*>(image)->fillRect(static_cast<int>(x0), static_cast<int>(y0),
                                                     static_cast<int>(width), static_cast<int>(height),
                                                     jadure::fromArgb(color_argb));
        return 0;
    }, 0);
}

void jadure_image_set_pixel(void* image, int32_t x, int32_t y, uint32_t color_argb) {
    if (!image) { setError("null image"); return; }
    guarded([&]() -> int {
        static_cast<jadure::Image*>(image)->setPixel(static_cast<int>(x), static_cast<int>(y),
                                                     jadure::fromArgb(color_argb));
        return 0;
    }, 0);
}

void jadure_image_draw_line(void* image, int32_t x0, int32_t y0, int32_t x1, int32_t y1,
                            uint32_t color_argb) {
    if (!image) { setError("null image"); return; }
    guarded([&]() -> int {
        static_cast<jadure::Image*>(image)->drawLine(static_cast<int>(x0), static_cast<int>(y0),
                                                     static_cast<int>(x1), static_cast<int>(y1),
                                                     jadure::fromArgb(color_argb));
        return 0;
    }, 0);
}

void* jadure_image_encode(void* image, uint64_t* out_len) {
    if (out_len) *out_len = 0;
    if (!image) { setError("null image"); return nullptr; }
    return guarded([&]() -> void* {
        std::vector<uint8_t> bytes = jadure::encode(*static_cast<jadure::Image*>(image));
        if (out_len) *out_len = static_cast<uint64_t>(bytes.size());
        return dupBytes(bytes.data(), bytes.size());
    }, static_cast<void*>(nullptr));
}

void* jadure_image_rasterize(void* image, int32_t* out_w, int32_t* out_h) {
    if (out_w) *out_w = 0;
    if (out_h) *out_h = 0;
    if (!image) { setError("null image"); return nullptr; }
    return guarded([&]() -> void* {
        jadure::Image* img = static_cast<jadure::Image*>(image);
        std::vector<uint32_t> px = img->rasterizeArgb();
        if (out_w) *out_w = img->width();
        if (out_h) *out_h = img->height();
        return dupBytes(px.data(), px.size() * sizeof(uint32_t));
    }, static_cast<void*>(nullptr));
}

// 解码命令行图像（不展开像素），返回 Image 句柄（可再用 jadure_image_rasterize 展开）
void* jadure_decode_image(const uint8_t* data, uint64_t size) {
    return guarded([&]() -> void* {
        return static_cast<void*>(new jadure::Image(jadure::decode(data, static_cast<size_t>(size))));
    }, static_cast<void*>(nullptr));
}

void jadure_free_buffer(void* p) {
    std::free(p);
}

}  // extern "C"
