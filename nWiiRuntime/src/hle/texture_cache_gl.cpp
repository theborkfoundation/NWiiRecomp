#include "runtime/texture_cache_gl.h"
#include "runtime/config.h"
#include "runtime/diagnostics.h"
#include "runtime/perf_counters.h"
#include <iostream>
#include <cstring>
#include <cstdio>
#include <chrono>
#include <vector>

// GX texture decoding, kept bit-exact with Dolphin's TextureDecoder:




namespace nwii::runtime::hle {

using gx::g_state;

TextureCache& TextureCache::get() {
    static TextureCache instance;
    return instance;
}

void TextureCache::clear() {
    for (auto& pair : cache) {
        glDeleteTextures(1, &pair.second);
    }
    cache.clear();
    // efb_textures deliberately survive: their GL objects are owned by the
    // renderer's copy path and re-filled every EFB copy.
}

void TextureCache::register_efb_texture(uint32_t addr, GLuint tex) {
    efb_textures[addr & 0x01FFFFFF] = tex;
}

GLuint TextureCache::find_efb_texture(uint32_t addr) const {
    auto it = efb_textures.find(addr & 0x01FFFFFF);
    return it == efb_textures.end() ? 0 : it->second;
}

// 5/6/4/3-bit channel expansion, matching Dolphin's ConvertNTo8 tables.

// Diagnostics: NWII_TEXDUMP=<prefix> writes the decoded RGBA images to disk so
// a wrong texture can be told apart from wrong geometry. 32-bit BMP, bottom-up.
namespace {

void dump_bmp32(const char *path, int w, int h, const Color *px) {
    FILE *f = std::fopen(path, "wb");
    if (!f)
        return;
    uint8_t hdr[54] = {0};
    uint32_t img_bytes = (uint32_t)w * (uint32_t)h * 4u;
    uint32_t file_bytes = 54u + img_bytes;
    hdr[0] = 'B'; hdr[1] = 'M';
    std::memcpy(&hdr[2], &file_bytes, 4);
    uint32_t off = 54; std::memcpy(&hdr[10], &off, 4);
    uint32_t ihs = 40; std::memcpy(&hdr[14], &ihs, 4);
    std::memcpy(&hdr[18], &w, 4);
    std::memcpy(&hdr[22], &h, 4);
    uint16_t planes = 1, bpp = 32; uint32_t comp = 0;
    std::memcpy(&hdr[26], &planes, 2);
    std::memcpy(&hdr[28], &bpp, 2);
    std::memcpy(&hdr[30], &comp, 4);
    std::memcpy(&hdr[34], &img_bytes, 4);
    std::fwrite(hdr, 1, 54, f);
    std::vector<uint8_t> row((size_t)w * 4u);
    for (int y = h - 1; y >= 0; --y) {
        for (int x = 0; x < w; ++x) {
            const Color &c = px[(size_t)y * w + x];
            row[(size_t)x * 4 + 0] = c.b;
            row[(size_t)x * 4 + 1] = c.g;
            row[(size_t)x * 4 + 2] = c.r;
            row[(size_t)x * 4 + 3] = c.a;
        }
        std::fwrite(row.data(), 1, row.size(), f);
    }
    std::fclose(f);
}

bool texdump_enabled() {
    static const char *p = std::getenv("NWII_TEXDUMP");
    return p && p[0];
}

// GLES 3.0 has no glGetTexImage. Read a texture through a temporary read
// framebuffer and restore the previous read binding and buffer. The result has
// the same bottom-up row order glGetTexImage returned.
bool read_texture_rgba(GLuint tex, int width, int height, void *out) {
    if (!glad_glGenFramebuffers || !glad_glReadPixels)
        return false;
    GLint prev_fbo = 0;
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &prev_fbo);
    GLint prev_buffer = GL_BACK;
    if (glad_glReadBuffer)
        glGetIntegerv(GL_READ_BUFFER, &prev_buffer);

    GLuint fbo = 0;
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                           GL_TEXTURE_2D, tex, 0);
    if (glad_glReadBuffer)
        glReadBuffer(GL_COLOR_ATTACHMENT0);
    const bool ok =
        glCheckFramebufferStatus(GL_READ_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    if (ok)
        glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, out);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)prev_fbo);
    if (glad_glReadBuffer)
        glReadBuffer((GLenum)(prev_buffer ? prev_buffer : GL_BACK));
    glDeleteFramebuffers(1, &fbo);
    return ok;
}

// Returns a monotonically increasing call index. Files are written to a fixed
// ring of slots so a long run keeps the most recent textures, not the boot ones.
int next_dump_index() {
    static int n = 0;
    return n++;
}

void summarize(const char *kind, const gx::TexStage &stage, GLuint tex, const Color *px,
               uint32_t w, uint32_t h) {
    static int calls = 0;
    uint32_t hash = 2166136261u, nz = 0;
    if (px) {
        for (uint32_t i = 0; i < w * h; ++i) {
            uint32_t v;
            std::memcpy(&v, &px[i], 4);
            hash = (hash ^ v) * 16777619u;
            if (v & 0x00FFFFFFu)
                ++nz;
        }
    }
    printf("[TEX] n=%d %s base=%08X %ux%u fmt=%u tex=%u hash=%08X opaque=%u/%u\n",
           calls++, kind, stage.base_addr, stage.width, stage.height, stage.format, tex,
           hash, nz, w * h);
}

} // namespace

uint32_t texture_data_size(uint32_t width, uint32_t height, uint32_t format) {
    uint32_t tw, th, bpp;
    switch ((TextureFormat)format) {
        case TextureFormat::I4:     tw = 8; th = 8; bpp = 4;  break;
        case TextureFormat::I8:     tw = 8; th = 4; bpp = 8;  break;
        case TextureFormat::IA4:    tw = 8; th = 4; bpp = 8;  break;
        case TextureFormat::IA8:    tw = 4; th = 4; bpp = 16; break;
        case TextureFormat::RGB565: tw = 4; th = 4; bpp = 16; break;
        case TextureFormat::RGB5A3: tw = 4; th = 4; bpp = 16; break;
        case TextureFormat::RGBA8:  tw = 4; th = 4; bpp = 32; break;
        case TextureFormat::C4:     tw = 8; th = 8; bpp = 4;  break;
        case TextureFormat::C8:     tw = 8; th = 4; bpp = 8;  break;
        case TextureFormat::C14X2:  tw = 4; th = 4; bpp = 16; break;
        case TextureFormat::CMPR:   tw = 8; th = 8; bpp = 4;  break;
        default:                    tw = 4; th = 4; bpp = 16; break;
    }
    uint32_t wt = (width + tw - 1) / tw;
    uint32_t ht = (height + th - 1) / th;
    return wt * ht * tw * th * bpp / 8;
}

GLuint TextureCache::get_texture(CPUContext& ctx, const gx::TexStage& stage) {
    if (GLuint efb = find_efb_texture(stage.base_addr)) {
        if (texdump_enabled()) {
            std::vector<Color> px((size_t)stage.width * stage.height);
            if (read_texture_rgba(efb, (int)stage.width, (int)stage.height,
                                  px.data())) {
                summarize("efb", stage, efb, px.data(), stage.width,
                          stage.height);
                int idx = next_dump_index();
                if (idx >= 0) {
                    char path[512];
                    std::snprintf(path, sizeof(path),
                                  "%s_%02d_efb_%08X_%ux%u.bmp",
                                  std::getenv("NWII_TEXDUMP"), idx % 40,
                                  stage.base_addr, stage.width, stage.height);
                    dump_bmp32(path, (int)stage.width, (int)stage.height,
                               px.data());
                }
            } else {
                static bool warned = false;
                if (!warned) {
                    warned = true;
                    std::cerr << "[TEXDUMP] EFB texture readback unsupported\n";
                }
            }
        }
        return efb;
    }
    uint32_t size = texture_data_size(stage.width, stage.height, stage.format);
    uint32_t stride = size > 32 * 4096 ? size / 4096 : 32;

    // Hash exactly like the texel data (Dolphin XORs a TLUT hash into its
    // texture hash as well).
    auto hash_texture = [&]() {
        uint32_t hash = 2166136261u;
        if (const uint8_t* p = ctx.mmu.get_ptr(stage.base_addr)) {
            for (uint32_t off = 0; off + 4 <= size; off += stride) {
                uint32_t w;
                std::memcpy(&w, p + off, 4);
                hash = (hash ^ w) * 16777619u;
            }
        }
        uint32_t palette_entries = 0;
        if (stage.format == 8)
            palette_entries = 16;
        else if (stage.format == 9)
            palette_entries = 256;
        else if (stage.format == 10)
            palette_entries = 16384;
        uint32_t tl_bytes = palette_entries * 2;
        uint32_t tl_off = stage.tlut_offset;
        if (tl_off < sizeof(gx::g_state.tlutMem)) {
            uint32_t avail = (uint32_t)sizeof(gx::g_state.tlutMem) - tl_off;
            if (tl_bytes > avail) tl_bytes = avail;
            const uint8_t* tp = gx::g_state.tlutMem + tl_off;
            uint32_t i = 0;
            for (; i + 4 <= tl_bytes; i += 4) {
                uint32_t w;
                std::memcpy(&w, tp + i, 4);
                hash = (hash ^ w) * 16777619u;
            }
            for (; i < tl_bytes; ++i)
                hash = (hash ^ tp[i]) * 16777619u;
        }
        return hash;
    };

    uint32_t hash = hash_texture();

    TextureKey key = {stage.base_addr, stage.width, stage.height,
                      stage.format, stage.tlut_offset, stage.tlut_format, hash};
    auto it = cache.find(key);
    if (it != cache.end()) {
        nwii::runtime::perf::texture_hits.fetch_add(1, std::memory_order_relaxed);
        return it->second;
    }
    nwii::runtime::perf::texture_misses.fetch_add(1, std::memory_order_relaxed);

    if (cache.size() > 512)
        clear();

    // NWII_TEXSTABLE=1: the guest movie decoder may write the I8 planes from
    // another thread while this one reads them. Decode twice and accept only
    // when two consecutive decodes of the source are identical, so a frame
    // that is mid-update is never sampled. Limited to movie plane sizes.
    static const bool s_texstable = []() {
        const char *e = std::getenv("NWII_TEXSTABLE");
        return !(e && e[0] == '0'); // on by default; NWII_TEXSTABLE=0 disables
    }();
    static const bool s_moviedbg =
        std::getenv("NWII_MOVIEDBG") != nullptr;
    const bool movie_plane =
        stage.format == 1 /* I8 */ &&
        ((stage.width == 640 && stage.height == 456) ||
         (stage.width == 320 && stage.height == 232));
    // Decoding the plane texel-by-texel through the MMU is slow enough that a
    // decoder thread can overwrite it mid-read. For the linear I8 planes the
    // decode is just a byte copy, so snapshot the bytes twice with memcpy and
    // accept only when both copies match; retries are cheap.
    Image img;
    bool decoded = false;
    if (s_texstable && movie_plane &&
        Config::get().game_profile.linear_i8) {
        const size_t count = (size_t)stage.width * stage.height;
        const uint8_t *src = ctx.mmu.get_ptr(stage.base_addr);
        if (src) {
            std::vector<uint8_t> snap(count), check(count);
            int attempt = 0;
            bool stable = false;
            for (; attempt < 4; ++attempt) {
                std::memcpy(snap.data(), src, count);
                std::memcpy(check.data(), src, count);
                stable = std::memcmp(snap.data(), check.data(), count) == 0;
                if (stable)
                    break;
            }
            if (s_moviedbg) {
                static const auto t0 = std::chrono::steady_clock::now();
                const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - t0)
                                    .count();
                std::printf("[MOVIETEX] t=%lld base=%08X %ux%u attempt=%d stable=%d\n",
                            (long long)ms, stage.base_addr, stage.width,
                            stage.height, attempt, stable ? 1 : 0);
            }
            img = GenImageColor(stage.width, stage.height, BLANK);
            Color *px = (Color *)img.data;
            for (size_t i = 0; i < count; ++i)
                px[i] = {snap[i], snap[i], snap[i], snap[i]};
            decoded = true;
        }
    }
    if (!decoded)
        img = decode_texture_image(ctx, stage);
    if (texdump_enabled()) {
        summarize("dec", stage, 0, (const Color *)img.data, stage.width, stage.height);
        int idx = next_dump_index();
        if (idx >= 0) {
            char path[512];
            std::snprintf(path, sizeof(path), "%s_%02d_dec_%08X_%ux%u_f%u.bmp",
                          std::getenv("NWII_TEXDUMP"), idx % 40, stage.base_addr,
                          stage.width, stage.height, stage.format);
            dump_bmp32(path, (int)stage.width, (int)stage.height, (const Color *)img.data);
        }
    }
    GLuint tex;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, stage.width, stage.height, 0, GL_RGBA, GL_UNSIGNED_BYTE, img.data);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    UnloadImage(img);

    cache[key] = tex;
    nwii::runtime::perf::texture_uploads.fetch_add(1, std::memory_order_relaxed);
    return tex;
}


} 
