#pragma once

#include <glad/glad.h>
#include "runtime/cpu_context.h"
#include "runtime/gx_state.h"

#include "runtime/gx/texture_decode.h"

#include <unordered_map>
#include <cstdint>
#include <cstdlib>

namespace nwii::runtime::hle {

struct TextureKey {
    uint32_t addr;
    uint32_t width;
    uint32_t height;
    uint32_t format;
    uint32_t tlut_offset;
    uint32_t tlut_format;
    uint32_t data_hash;

    bool operator==(const TextureKey& other) const {
        return addr == other.addr && width == other.width &&
               height == other.height && format == other.format &&
               tlut_offset == other.tlut_offset &&
               tlut_format == other.tlut_format &&
               data_hash == other.data_hash;
    }
};

struct TextureKeyHash {
    std::size_t operator()(const TextureKey& k) const {
        std::size_t h = k.addr;
        h = h * 31 + k.width;
        h = h * 31 + k.height;
        h = h * 31 + k.format;
        h = h * 31 + k.tlut_offset;
        h = h * 31 + k.tlut_format;
        h = h * 31 + k.data_hash;
        return h;
    }
};

class TextureCache {
public:
    static TextureCache& get();

    GLuint get_texture(CPUContext& ctx, const gx::TexStage& stage);

    // EFB copy-to-texture: the renderer registers the GL texture holding an
    // EFB copy under the guest RAM address the game targeted; a texture stage
    // whose base_addr matches samples that copy directly (guest RAM was never
    // written, decoding it would show garbage).
    void register_efb_texture(uint32_t addr, GLuint tex);
    GLuint find_efb_texture(uint32_t addr) const;

    void clear();

private:
    TextureCache() = default;

    std::unordered_map<TextureKey, GLuint, TextureKeyHash> cache;
    std::unordered_map<uint32_t, GLuint> efb_textures;

};

uint32_t texture_data_size(uint32_t width, uint32_t height, uint32_t format);

} 
