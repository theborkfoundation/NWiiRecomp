#pragma once

// CPU-side GX texture decoding, shared by every backend. The GL cache used to
// own this; the Vulkan renderer needs the same bit-exact decode, so it lives
// here and each backend only handles upload and sampling.

#include "runtime/cpu_context.h"
#include "runtime/gx_state.h"

#include <cstdint>
#include <cstdlib>

struct Color {
    uint8_t r, g, b, a;
};

struct Image {
    void *data;
    int width;
    int height;
    int mipmaps;
    int format;
};

inline Image GenImageColor(int width, int height, Color color) {
    Image img;
    img.width = width;
    img.height = height;
    img.data = malloc(width * height * sizeof(Color));
    for (int i = 0; i < width * height; i++) ((Color*)img.data)[i] = color;
    return img;
}
inline void UnloadImage(Image img) { free(img.data); }

#define BLANK Color{0,0,0,0}
#define MAGENTA Color{255,0,255,255}

namespace nwii::runtime::hle {

enum class TextureFormat {
    I4 = 0, I8 = 1, IA4 = 2, IA8 = 3, RGB565 = 4, RGB5A3 = 5,
    RGBA8 = 6, C4 = 8, C8 = 9, C14X2 = 10, CMPR = 14
};

// Decode one GX texture stage from guest memory into RGBA8. The caller owns
// `data` and frees it with UnloadImage.
Image decode_texture_image(CPUContext &ctx, const gx::TexStage &stage);

} // namespace nwii::runtime::hle
