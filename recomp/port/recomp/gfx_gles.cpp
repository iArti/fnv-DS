// GLES 3 backend for the PAL's Direct3D 9 command ring (gfx_gles.h). Mirrors web/recomp/renderer.js:
//   - textures: D3D formats map to GL formats; BGRA data is swapped on upload; DXT/ATI blocks are decoded on the CPU
//     when the driver does not support BC textures; FNV_TEX_SKIP (default 1) drops the top mip of big textures to save memory;
//   - shaders: translated at creation (gfx_d3dbc.cpp), programs linked per VS/PS pair on first use;
//   - Y flip: shaders negate gl_Position.y, so images are stored top row first as in D3D and viewports/scissors keep
//     D3D's top-left coordinates; the Present blit flips the back buffer onto the window;
//   - culling: with y negated, window coordinates equal D3D's top-left screen coordinates numerically, so a triangle
//     D3D calls clockwise (in its y-down frame) has positive area, which GL calls counter-clockwise: D3D's front face
//     is GL_CCW here (glFrontFace(GL_CCW) throughout; measured: GL_CW culled every draw).
#include "gfx_gles.h"

#include <GLES3/gl3.h>
#include <EGL/egl.h>
#ifndef GL_DEPTH_STENCIL_TEXTURE_MODE
#define GL_DEPTH_STENCIL_TEXTURE_MODE 0x90EA       // GLES 3.1: sample the depth of a depth-stencil texture
#endif

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <fcntl.h>
#include <sys/stat.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <chrono>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "gfx_d3dbc.h"
#include "gfx_texpack.h"
#ifdef FNV_ETCPAK
#include "ProcessRGB.hpp"
#endif
#include "pal_d3d9.h"
#include "pal_occlusion.h"

namespace {

void glog(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void glog(const char* fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    fnv_host_log(buf);
}
float fl(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
uint32_t fourcc(const char* c) { return (uint32_t)c[0] | ((uint32_t)c[1] << 8) | ((uint32_t)c[2] << 16) | ((uint32_t)c[3] << 24); }
const uint32_t F_DXT1 = fourcc("DXT1"), F_DXT2 = fourcc("DXT2"), F_DXT3 = fourcc("DXT3"), F_DXT4 = fourcc("DXT4"),
               F_DXT5 = fourcc("DXT5"), F_ATI1 = fourcc("ATI1"), F_ATI2 = fourcc("ATI2"), F_INTZ = fourcc("INTZ"),
               F_NULL = fourcc("NULL");

// ---- render states (D3DRENDERSTATETYPE) -----------------------------------------------------------------------------
enum
{
    RS_ZENABLE = 7, RS_ZWRITEENABLE = 14, RS_ALPHATESTENABLE = 15, RS_SRCBLEND = 19, RS_DESTBLEND = 20, RS_CULLMODE = 22,
    RS_ZFUNC = 23, RS_ALPHAREF = 24, RS_ALPHAFUNC = 25, RS_ALPHABLENDENABLE = 27, RS_STENCILENABLE = 52,
    RS_STENCILFAIL = 53, RS_STENCILZFAIL = 54, RS_STENCILPASS = 55, RS_STENCILFUNC = 56, RS_STENCILREF = 57,
    RS_STENCILMASK = 58, RS_STENCILWRITEMASK = 59, RS_COLORWRITEENABLE = 168, RS_BLENDOP = 171,
    RS_SCISSORTESTENABLE = 174, RS_SLOPESCALEDEPTHBIAS = 175, RS_TWOSIDEDSTENCILMODE = 185, RS_CCW_STENCILFAIL = 186,
    RS_CCW_STENCILZFAIL = 187, RS_CCW_STENCILPASS = 188, RS_CCW_STENCILFUNC = 189, RS_BLENDFACTOR = 193,
    RS_DEPTHBIAS = 195, RS_SEPARATEALPHABLENDENABLE = 206, RS_SRCBLENDALPHA = 207, RS_DESTBLENDALPHA = 208,
    RS_BLENDOPALPHA = 209,
};

GLenum blend_factor(uint32_t b)
{
    switch (b)
    {
    case 1: return GL_ZERO; case 2: return GL_ONE; case 3: return GL_SRC_COLOR; case 4: return GL_ONE_MINUS_SRC_COLOR;
    case 5: return GL_SRC_ALPHA; case 6: return GL_ONE_MINUS_SRC_ALPHA; case 7: return GL_DST_ALPHA;
    case 8: return GL_ONE_MINUS_DST_ALPHA; case 9: return GL_DST_COLOR; case 10: return GL_ONE_MINUS_DST_COLOR;
    case 11: return GL_SRC_ALPHA_SATURATE; case 12: return GL_SRC_ALPHA; case 13: return GL_ONE_MINUS_SRC_ALPHA;
    case 14: return GL_CONSTANT_COLOR; case 15: return GL_ONE_MINUS_CONSTANT_COLOR; default: return GL_ONE;
    }
}
GLenum blend_op(uint32_t o)
{
    switch (o) { case 2: return GL_FUNC_SUBTRACT; case 3: return GL_FUNC_REVERSE_SUBTRACT; case 4: return GL_MIN; case 5: return GL_MAX;
                 default: return GL_FUNC_ADD; }
}
GLenum cmp_func(uint32_t c)
{
    switch (c) { case 1: return GL_NEVER; case 2: return GL_LESS; case 3: return GL_EQUAL; case 4: return GL_LEQUAL;
                 case 5: return GL_GREATER; case 6: return GL_NOTEQUAL; case 7: return GL_GEQUAL; default: return GL_ALWAYS; }
}
GLenum stencil_op(uint32_t o)
{
    switch (o) { case 2: return GL_ZERO; case 3: return GL_REPLACE; case 4: return GL_INCR; case 5: return GL_DECR;
                 case 6: return GL_INVERT; case 7: return GL_INCR_WRAP; case 8: return GL_DECR_WRAP; default: return GL_KEEP; }
}
GLenum address(uint32_t a)
{
    switch (a) { case 2: return GL_MIRRORED_REPEAT; case 3: case 4: case 5: return GL_CLAMP_TO_EDGE; default: return GL_REPEAT; }
}

// ---- formats ------------------------------------------------------------------------------------------------------
enum Conv { C_NONE, C_BGRA, C_16TO8, C_BLOCK, C_DROP };
struct Fmt
{
    GLenum ifmt = GL_RGBA8, fmt = GL_RGBA, type = GL_UNSIGNED_BYTE;
    Conv conv = C_NONE;
    GLint swz[4] = {GL_RED, GL_GREEN, GL_BLUE, GL_ALPHA};
    bool depth = false, none = false, renderable = true;
    uint32_t bpp = 4;                   // bytes per pixel of the data the PAL sends (not blocks)
};
bool g_float_rt = false;
Fmt format_of(uint32_t f, bool target)
{
    Fmt m;
    auto sw = [&](GLint r, GLint g, GLint b, GLint a) { m.swz[0] = r; m.swz[1] = g; m.swz[2] = b; m.swz[3] = a; };
    switch (f)
    {
    case 21: m.conv = target ? C_NONE : C_BGRA; break;
    case 22: m.conv = target ? C_NONE : C_BGRA; sw(GL_RED, GL_GREEN, GL_BLUE, GL_ONE); break;
    case 32: break;
    case 33: sw(GL_RED, GL_GREEN, GL_BLUE, GL_ONE); break;
    case 23: m.ifmt = GL_RGB565; m.fmt = GL_RGB; m.type = GL_UNSIGNED_SHORT_5_6_5; m.bpp = 2; break;
    case 24: case 25: case 26: m.conv = target ? C_NONE : C_16TO8; m.bpp = 2; if (f == 24) sw(GL_RED, GL_GREEN, GL_BLUE, GL_ONE); break;
    case 28: m.ifmt = GL_R8; m.fmt = GL_RED; m.bpp = 1; sw(GL_ZERO, GL_ZERO, GL_ZERO, GL_RED); m.renderable = false; break;
    case 50: m.ifmt = GL_R8; m.fmt = GL_RED; m.bpp = 1; sw(GL_RED, GL_RED, GL_RED, GL_ONE); m.renderable = false; break;
    case 51: m.ifmt = GL_RG8; m.fmt = GL_RG; m.bpp = 2; sw(GL_RED, GL_RED, GL_RED, GL_GREEN); m.renderable = false; break;
    case 31: m.ifmt = GL_RGB10_A2; m.type = GL_UNSIGNED_INT_2_10_10_10_REV; break;
    case 35: m.ifmt = GL_RGB10_A2; m.type = GL_UNSIGNED_INT_2_10_10_10_REV; sw(GL_BLUE, GL_GREEN, GL_RED, GL_ALPHA); break;
    case 36: m.ifmt = GL_RGBA16F; m.type = GL_HALF_FLOAT; m.bpp = 8; m.conv = C_DROP; break;   // unorm16: no GLES format
    case 111: m.ifmt = GL_R16F; m.fmt = GL_RED; m.type = GL_HALF_FLOAT; m.bpp = 2; break;
    case 112: m.ifmt = GL_RG16F; m.fmt = GL_RG; m.type = GL_HALF_FLOAT; m.bpp = 4; break;
    case 113: m.ifmt = GL_RGBA16F; m.type = GL_HALF_FLOAT; m.bpp = 8; break;
    case 114: m.ifmt = GL_R32F; m.fmt = GL_RED; m.type = GL_FLOAT; m.bpp = 4; break;
    case 115: m.ifmt = GL_RG32F; m.fmt = GL_RG; m.type = GL_FLOAT; m.bpp = 8; break;
    case 116: m.ifmt = GL_RGBA32F; m.type = GL_FLOAT; m.bpp = 16; break;
    case 71: case 73: case 75: case 77: case 79: case 80: case 82: case 83:
        m.ifmt = GL_DEPTH24_STENCIL8; m.fmt = GL_DEPTH_STENCIL; m.type = GL_UNSIGNED_INT_24_8; m.depth = true; break;
    default:
        if (f == F_INTZ) { m.ifmt = GL_DEPTH24_STENCIL8; m.fmt = GL_DEPTH_STENCIL; m.type = GL_UNSIGNED_INT_24_8; m.depth = true; }
        else if (f == F_NULL) m.none = true;
        else if (f == F_DXT1 || f == F_DXT2 || f == F_DXT3 || f == F_DXT4 || f == F_DXT5 || f == F_ATI1 || f == F_ATI2) m.conv = C_BLOCK;
        break;
    }
    // FNV_GFX_HDR8: half-float render targets stored as RGBA8 (half the bandwidth; HDR above 1.0 clips)
    static bool hdr8 = getenv("FNV_GFX_HDR8") && atoi(getenv("FNV_GFX_HDR8"));
    if (target && hdr8 && m.type == GL_HALF_FLOAT) { m.ifmt = GL_RGBA8; m.fmt = GL_RGBA; m.type = GL_UNSIGNED_BYTE; m.bpp = 4; }
    if ((m.type == GL_HALF_FLOAT || m.type == GL_FLOAT) && !g_float_rt) m.renderable = false;
    return m;
}

// ---- resources ------------------------------------------------------------------------------------------------------
struct Tex
{
    uint32_t id, kind, fmt, w, h, depth, levels, usage;
    Fmt f;
    GLuint gl = 0;
    GLenum target = GL_TEXTURE_2D;
    uint32_t skip = 0, gw = 1, gh = 1, glevels = 1;
    bool render = false;
    bool deferred = false;          // DXT: GL storage made on the first upload, once its format (ETC2 RGB/RGBA) is known
    uint32_t cfmt = 0;              // the compressed GL format of the storage (0: uncompressed)
    uint32_t uploaded_frame = 0, created_frame = 0;   // diagnosis (slow draws)
};

// texture packs (gfx_texpack.h): the index in memory, the data read on demand
struct Pack { int fd = -1; std::string path; std::vector<texpack::Entry> idx; uint32_t skip = 0; };
struct Buf
{
    uint32_t id, size, kind;
    GLuint gl = 0;                  // its own GL buffer, or the arena's (suballocated)
    int arena = -1;                 // suballocated: index into Gles::arenas, data at [base, base + size)
    uint32_t base = 0;
    uint32_t vlo = ~0u, vhi = 0;    // suballocated: bytes written so far (a rewrite moves it to its own buffer)
};
struct Elem { uint32_t stream, offset, type, usage, index; };
struct Shader { uint32_t id, stage; D3dShaderInfo info; bool ok = false; };
static double gfx_now_ms()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec * 1e-6;
}

struct Program
{
    GLuint prog = 0;
    bool ok = false;
    bool pending = false;           // FNV_SHADER_ASYNC: being compiled/loaded on the shader thread; its draws are skipped
    uint64_t serial = 0;
    std::shared_ptr<Shader> vs, ps;
    GLint vc = -1, pc = -1, vci = -1, pci = -1, vcb = -1, pcb = -1, bgra = -1, afunc = -1, aref = -1;
    uint32_t vver = ~0u, pver = ~0u, viver = ~0u, piver = ~0u, vbver = ~0u, pbver = ~0u;
    int bgra_val = -1, afunc_val = -1;
    float aref_val = -1;
    // constant upload: what this program's vc/pc arrays hold (uniforms are per-program state), so a change re-sends
    // only the registers that differ; vc_seq/pc_seq: the array elements have consecutive locations (checked at link)
    std::vector<float> vshadow, pshadow;
    bool vc_seq = false, pc_seq = false;
};
struct Stream { uint32_t id = 0, offset = 0, stride = 0, freq = 1; };
struct Target { uint32_t id = 0, face = 0, level = 0; };

}  // namespace

struct Gles
{
    int win_w, win_h;
    std::unordered_map<uint32_t, std::unique_ptr<Tex>> tex;
    std::unordered_map<uint32_t, std::unique_ptr<Buf>> bufs;
    std::unordered_map<uint32_t, std::vector<Elem>> decls;
    std::unordered_map<uint32_t, std::vector<Elem>> fvf_decls;
    std::unordered_map<uint32_t, std::shared_ptr<Shader>> shaders;
    std::map<std::pair<uint32_t, uint32_t>, std::unique_ptr<Program>> programs;
    std::map<std::string, std::shared_ptr<Shader>> by_sha;

    uint32_t rs[256] = {};
    uint32_t ss[20][14] = {};
    uint32_t stage_tex[20] = {};
    uint32_t vs = 0, ps = 0, decl = 0, fvf = 0, indices = 0;
    Stream streams[16];
    Target rt[4];
    uint32_t ds = 0;
    int32_t viewport[4] = {0, 0, 1, 1};
    float zmin = 0, zmax = 1;
    int32_t scissor[4] = {0, 0, 0, 0};
    float vsc[256 * 4] = {}, psc[224 * 4] = {};
    int32_t vsi[16 * 4] = {}, psi[16 * 4] = {}, vsb[16] = {}, psb[16] = {};
    uint32_t vver = 1, pver = 1, viver = 1, piver = 1, vbver = 1, pbver = 1;

    GLuint vao = 0, up_vb = 0, up_ib = 0;
    uint32_t up_vb_off = 0, up_ib_off = 0;
    const uint32_t kUpSize = 4u << 20;
    std::map<std::vector<uint32_t>, GLuint> fbos;
    GLuint read_fbo = 0, draw_fbo = 0;
    GLuint dummy2d = 0, dummycube = 0, dummy3d = 0;
    std::map<std::vector<uint32_t>, GLuint> samplers;
    std::map<std::pair<uint32_t, uint32_t>, GLuint> sub_depth;     // size -> substitute depth renderbuffer
    uint32_t tex_skip = 1;
    int debug_mode = getenv("FNV_GFX_DEBUG") ? atoi(getenv("FNV_GFX_DEBUG")) : 0;
    bool mediump_ps = !getenv("FNV_GFX_MEDIUMP") || atoi(getenv("FNV_GFX_MEDIUMP"));   // default on: +15% at the porch
    bool no_textures = true;            // FNV_GFX_NOTEX: no texture storage, shaders sample white (default: on
                                        // unless a texture pack is loaded)
    std::vector<Pack> packs;            // FNV_TEXPACK="a;b" (default textures.etc2pack next to the binary)
    uint32_t pack_hits = 0, pack_misses = 0;
    double encode_ms = 0;
    int max_units = 16;

    // GL state cache
    GLuint cur_prog = 0, cur_fbo = ~0u;
    GLuint unit_tex[32] = {}, unit_smp[32] = {};
    GLenum unit_target[32] = {};
    int enabled_attribs = 0;
    // vertex input cache (the one VAO's attribute pointers and element buffer): a draw that sets the same buffer,
    // format, stride, offset and divisor skips the GL calls. FNV_GFX_ATTR_CACHE=0 off. Invalidated when a buffer is
    // deleted (its name can come back for a new buffer).
    struct Attr { GLuint buf = 0; GLint size = 0; GLenum type = 0; GLboolean norm = 0; uint32_t stride = 0, offset = 0, div = 0; bool valid = false; };
    Attr attr[16];
    GLuint cur_ebo = ~0u;
    bool attr_cache = !getenv("FNV_GFX_ATTR_CACHE") || atoi(getenv("FNV_GFX_ATTR_CACHE")) != 0;
    bool const_diff = !getenv("FNV_GFX_CONST_DIFF") || atoi(getenv("FNV_GFX_CONST_DIFF")) != 0;
    // FNV_GFX_EXP (diagnosis only, renders wrong): 1 constants sent once per program, never updated; 2 texture units
    // keep their first binding
    int gfx_exp = getenv("FNV_GFX_EXP") ? atoi(getenv("FNV_GFX_EXP")) : 0;
    uint64_t st_attr_set = 0, st_attr_skip = 0, st_const_regs = 0, st_const_full = 0;
    void forget_buffer(GLuint g)
    {
        for (auto& a : attr) if (a.buf == g) a.valid = false;
        if (cur_ebo == g) cur_ebo = ~0u;
    }

    // ---- static buffer suballocation (FNV_GFX_SUBALLOC=0 off) ------------------------------------------------------
    // Mesa Panfrost gives every GL buffer its own kernel buffer object, and each job submission locks and fences every
    // object its batch uses: with the game's ~2400 small mesh buffers that was ~20% of the renderer thread (wall save).
    // Buffers made without D3DUSAGE_DYNAMIC, up to 256 KB, live in shared 2 MB GL buffers ("arenas", 16-byte aligned
    // ranges). Their writes are unsynchronized maps: a range is either new or was freed by a buffer destroyed in a
    // frame the GPU has finished (one fence per frame). A write over bytes already written (FaceGen rewrites a head's
    // positions in place) first moves the buffer to its own GL buffer (GPU copy).
    struct Arena { GLuint gl = 0; uint32_t top = 0, live = 0; std::map<uint32_t, std::pair<uint32_t, uint32_t>> holes; };
    std::vector<Arena> arenas;                          // holes: offset -> (size, frame it was freed in)
    const uint32_t kArena = 2u << 20, kSubMax = 256u << 10;
    const bool suballoc = !getenv("FNV_GFX_SUBALLOC") || atoi(getenv("FNV_GFX_SUBALLOC"));
    std::deque<std::pair<uint32_t, GLsync>> frame_fences;
    uint32_t frames_done = 0;                           // the GPU has finished every frame before this one
    uint32_t st_sub_moved = 0;
    bool sub_alloc(uint32_t size, int& arena, uint32_t& base)
    {
        uint32_t sz = (size + 15) & ~15u;
        for (size_t i = 0; i < arenas.size(); ++i)
        {
            Arena& a = arenas[i];
            for (auto h = a.holes.begin(); h != a.holes.end(); ++h)
            {
                if (h->second.first < sz || h->second.second >= frames_done) continue;   // too small, or maybe in use
                uint32_t off = h->first, hs = h->second.first, hf = h->second.second;
                a.holes.erase(h);
                if (hs > sz) a.holes[off + sz] = {hs - sz, hf};
                a.live += sz; arena = (int)i; base = off;
                return true;
            }
        }
        for (size_t i = 0; i < arenas.size(); ++i)
            if (arenas[i].top + sz <= kArena) { Arena& a = arenas[i]; base = a.top; a.top += sz; a.live += sz; arena = (int)i; return true; }
        Arena a;
        glGenBuffers(1, &a.gl);
        glBindBuffer(GL_COPY_WRITE_BUFFER, a.gl);
        glBufferData(GL_COPY_WRITE_BUFFER, kArena, nullptr, GL_STATIC_DRAW);
        a.top = sz; a.live = sz;
        arenas.push_back(std::move(a));
        arena = (int)arenas.size() - 1; base = 0;
        return true;
    }
    void sub_free(Buf& b)
    {
        Arena& a = arenas[b.arena];
        uint32_t off = b.base, sz = (b.size + 15) & ~15u, fr = frames;
        a.live -= sz;
        auto next = a.holes.lower_bound(off);
        if (next != a.holes.end() && next->first == off + sz) { sz += next->second.first; fr = std::max(fr, next->second.second); a.holes.erase(next); }
        auto prev = a.holes.lower_bound(off);
        if (prev != a.holes.begin())
        {
            --prev;
            if (prev->first + prev->second.first == off) { off = prev->first; sz += prev->second.first; fr = std::max(fr, prev->second.second); a.holes.erase(prev); }
        }
        a.holes[off] = {sz, fr};
        b.arena = -1;
    }
    void sub_move_out(Buf& b)                           // to its own GL buffer, contents copied on the GPU
    {
        GLuint g;
        glGenBuffers(1, &g);
        glBindBuffer(GL_COPY_WRITE_BUFFER, g);
        glBufferData(GL_COPY_WRITE_BUFFER, b.size, nullptr, GL_DYNAMIC_DRAW);
        glBindBuffer(GL_COPY_READ_BUFFER, arenas[b.arena].gl);
        glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, b.base, 0, b.size);
        sub_free(b);
        b.gl = g; b.base = 0;
        ++st_sub_moved;
    }
    void frame_fence()                                  // after each frame's last command (present)
    {
        if (arenas.empty()) return;
        frame_fences.push_back({frames, glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0)});
        while (!frame_fences.empty())
        {
            GLenum r = glClientWaitSync(frame_fences.front().second, 0, 0);
            if (r != GL_ALREADY_SIGNALED && r != GL_CONDITION_SATISFIED) break;
            frames_done = frame_fences.front().first + 1;
            glDeleteSync(frame_fences.front().second);
            frame_fences.pop_front();
        }
    }

    // statistics
    uint32_t frames = 0, draws = 0, skipped_ff = 0, skipped_prog = 0, skipped_other = 0;
    std::map<std::string, int> warned;
    std::map<uint32_t, std::pair<int, uint32_t>> dbg_targets;
    std::map<uint32_t, uint64_t> dbg_prims;                          // vertices/indices submitted per target   // FNV_GFX_DEBUG: draws per colour target in one frame

    void warn(const std::string& w)
    {
        int& n = warned[w];
        if (n++ < 3) glog("[gfx] %s\n", w.c_str());
    }

    // ---- setup --------------------------------------------------------------------------------------------------
    void init()
    {
        const char* ext = (const char*)glGetString(GL_EXTENSIONS);
        g_float_rt = ext && (strstr(ext, "GL_EXT_color_buffer_float") || strstr(ext, "GL_EXT_color_buffer_half_float"));
        glog("[gfx] extensions: %s\n", ext ? ext : "(none)");
        glGetIntegerv(GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS, &max_units);
        if (max_units > 32) max_units = 32;
        if (const char* s = getenv("FNV_TEX_SKIP")) tex_skip = (uint32_t)atoi(s);
        load_packs();
        no_textures = packs.empty();
        if (const char* s = getenv("FNV_GFX_NOTEX")) no_textures = atoi(s) != 0;
        glGenVertexArrays(1, &vao);
        glBindVertexArray(vao);
        g_pal_buf_readback = true;                      // this renderer answers OP_READ_BUFFER (pal_d3d9.h)
        glGenBuffers(1, &up_vb);
        glBindBuffer(GL_ARRAY_BUFFER, up_vb);
        glBufferData(GL_ARRAY_BUFFER, kUpSize, nullptr, GL_STREAM_DRAW);
        glGenBuffers(1, &up_ib);
        glBindBuffer(GL_COPY_WRITE_BUFFER, up_ib);
        glBufferData(GL_COPY_WRITE_BUFFER, kUpSize, nullptr, GL_STREAM_DRAW);
        glGenFramebuffers(1, &read_fbo);
        glGenFramebuffers(1, &draw_fbo);
        // unbound textures sample black as in D3D; without textures everything samples white instead
        uint8_t black[4] = {0, 0, 0, 255};
        if (no_textures) black[0] = black[1] = black[2] = 255;
        glGenTextures(1, &dummy2d);
        glBindTexture(GL_TEXTURE_2D, dummy2d);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, black);
        glGenTextures(1, &dummycube);
        glBindTexture(GL_TEXTURE_CUBE_MAP, dummycube);
        for (int i = 0; i < 6; ++i) glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + i, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, black);
        glGenTextures(1, &dummy3d);
        glBindTexture(GL_TEXTURE_3D, dummy3d);
        glTexImage3D(GL_TEXTURE_3D, 0, GL_RGBA8, 1, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, black);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glFrontFace(GL_CCW);                             // D3D's clockwise front face, after the y flip
        default_states();
        glog("[gfx] backend up: %d texture units, float targets %s, top mips dropped: %u, textures %s\n", max_units,
             g_float_rt ? "yes" : "no", tex_skip, no_textures ? "off (FNV_GFX_NOTEX)" : "on");
    }

    void default_states()
    {
        rs[RS_ZENABLE] = 1; rs[RS_ZWRITEENABLE] = 1; rs[RS_SRCBLEND] = 2; rs[RS_DESTBLEND] = 1; rs[RS_CULLMODE] = 3;
        rs[RS_ZFUNC] = 4; rs[RS_ALPHAFUNC] = 8; rs[RS_STENCILFAIL] = 1; rs[RS_STENCILZFAIL] = 1; rs[RS_STENCILPASS] = 1;
        rs[RS_STENCILFUNC] = 8; rs[RS_STENCILMASK] = 0xffffffff; rs[RS_STENCILWRITEMASK] = 0xffffffff;
        rs[RS_COLORWRITEENABLE] = 15; rs[RS_BLENDOP] = 1; rs[RS_CCW_STENCILFAIL] = 1; rs[RS_CCW_STENCILZFAIL] = 1;
        rs[RS_CCW_STENCILPASS] = 1; rs[RS_CCW_STENCILFUNC] = 8; rs[RS_BLENDFACTOR] = 0xffffffff; rs[RS_SRCBLENDALPHA] = 2;
        rs[RS_DESTBLENDALPHA] = 1; rs[RS_BLENDOPALPHA] = 1;
        for (auto& s : ss) { s[1] = s[2] = s[3] = 1; s[5] = s[6] = 1; s[7] = 0; s[10] = 1; }
    }

    // ---- textures -----------------------------------------------------------------------------------------------
    void create_texture(const uint32_t* w)
    {
        auto t = std::make_unique<Tex>();
        t->id = w[0]; t->kind = w[1]; t->fmt = w[2]; t->w = w[3] ? w[3] : 1; t->h = w[4] ? w[4] : 1;
        t->depth = w[5] ? w[5] : 1; t->levels = w[6]; t->usage = w[7];
        t->render = t->kind == 3 || t->kind == 4 || (t->usage & 3);
        t->f = format_of(t->fmt, t->render);
        if (t->kind == 4 || (t->usage & 2)) { t->f = format_of(75, true); }
        destroy(t->id);
        // FNV_GFX_NOTEX: only render targets and depth surfaces get storage (the passes need them)
        if (t->f.none || (no_textures && !t->render)) { tex[t->id] = std::move(t); return; }
        uint32_t maxdim = t->w > t->h ? t->w : t->h;
        if (t->kind == 2 && t->depth > maxdim) maxdim = t->depth;
        uint32_t full = 1;
        while ((maxdim >> full) > 0) ++full;
        uint32_t levels = t->levels && t->levels < full ? t->levels : full;
        if (t->render) levels = t->levels ? (t->levels < full ? t->levels : full) : 1;
        t->skip = (!t->render && t->kind != 2 && tex_skip && levels > tex_skip && maxdim >= 512) ? tex_skip : 0;
        t->gw = t->w >> t->skip ? t->w >> t->skip : 1;
        t->gh = t->h >> t->skip ? t->h >> t->skip : 1;
        t->glevels = levels - t->skip;
        t->target = t->kind == 1 ? GL_TEXTURE_CUBE_MAP : t->kind == 2 ? GL_TEXTURE_3D : GL_TEXTURE_2D;
        if (t->f.conv == C_BLOCK && t->kind != 2) { t->deferred = true; tex[t->id] = std::move(t); return; }
        GLenum ifmt = t->f.conv == C_BLOCK || t->f.conv == C_16TO8 ? GL_RGBA8 : t->f.ifmt;
        alloc(t.get(), ifmt);
        // GL leaves new storage undefined (Mali: whatever was in that memory); D3D drivers hand out cleared render
        // targets in practice, and the game's menu backdrops and blurs read texels it never wrote (garbage at the edges
        // around the Pip-Boy, the smeared right quarter of the pause backdrop)
        if (t->render && t->f.renderable && !t->f.depth && t->target == GL_TEXTURE_2D)
        {
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, draw_fbo);
            glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t->gl, 0);
            set_enable(GL_SCISSOR_TEST, 0, gs.scissor);
            if (gs.cmask != 15) { glColorMask(1, 1, 1, 1); gs.cmask = 15; }
            if (glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE)
            {
                glClearColor(0, 0, 0, 0);
                glClear(GL_COLOR_BUFFER_BIT);
            }
            glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            cur_fbo = ~0u;
        }
        tex[t->id] = std::move(t);
    }

    void alloc(Tex* t, GLenum ifmt)
    {
        glGenTextures(1, &t->gl);
        active_unit(0);
        glBindTexture(t->target, t->gl);
        unit_tex[0] = 0;                                // the unit-0 binding changed behind the cache
        if (t->target == GL_TEXTURE_3D) glTexStorage3D(GL_TEXTURE_3D, t->glevels, ifmt, t->gw, t->gh, t->depth);
        else glTexStorage2D(t->target, t->glevels, ifmt, t->gw, t->gh);
        GLenum swz[4] = {GL_TEXTURE_SWIZZLE_R, GL_TEXTURE_SWIZZLE_G, GL_TEXTURE_SWIZZLE_B, GL_TEXTURE_SWIZZLE_A};
        for (int i = 0; i < 4; ++i) glTexParameteri(t->target, swz[i], t->f.swz[i]);
        glTexParameteri(t->target, GL_TEXTURE_MAX_LEVEL, (GLint)t->glevels - 1);
        if (t->f.depth) glTexParameteri(t->target, GL_DEPTH_STENCIL_TEXTURE_MODE, GL_DEPTH_COMPONENT);
    }

    // ---- texture packs ------------------------------------------------------------------------------------------
    void load_packs()
    {
        std::string list = getenv("FNV_TEXPACK") ? getenv("FNV_TEXPACK") : "textures.etc2pack";
        for (size_t a = 0; a < list.size();)
        {
            size_t b = list.find(';', a);
            if (b == std::string::npos) b = list.size();
            std::string path = list.substr(a, b - a);
            a = b + 1;
            if (path.empty()) continue;
            Pack pk;
            pk.path = path;
            pk.fd = open(path.c_str(), O_RDONLY);
            if (pk.fd < 0) { if (getenv("FNV_TEXPACK")) glog("[gfx] texture pack %s: cannot open\n", path.c_str()); continue; }
            texpack::Header h;
            if (pread(pk.fd, &h, sizeof h, 0) != (ssize_t)sizeof h || memcmp(h.magic, texpack::kMagic, 8) || h.version != texpack::kVersion)
            {
                glog("[gfx] texture pack %s: not a version-%u pack\n", path.c_str(), texpack::kVersion);
                close(pk.fd);
                continue;
            }
            pk.idx.resize(h.count);
            pk.skip = h.skip;
            size_t n = (size_t)h.count * sizeof(texpack::Entry);
            if (pread(pk.fd, pk.idx.data(), n, sizeof h) != (ssize_t)n) { close(pk.fd); continue; }
            glog("[gfx] texture pack %s: %u levels (top mips skipped: %u%s)\n", path.c_str(), h.count, h.skip,
                 h.skip != tex_skip ? ", differs from FNV_TEX_SKIP: those levels are encoded at run time" : "");
            packs.push_back(std::move(pk));
        }
    }

    // a pack entry for this level (glfmt 0: any format); `which` gets the pack
    const texpack::Entry* find(uint64_t hash, uint32_t w, uint32_t h, uint32_t glfmt, const Pack** which)
    {
        for (const Pack& pk : packs)
        {
            auto it = std::lower_bound(pk.idx.begin(), pk.idx.end(), hash,
                                       [](const texpack::Entry& e, uint64_t v) { return e.hash < v; });
            for (; it != pk.idx.end() && it->hash == hash; ++it)
                if (it->w == w && it->h == h && (!glfmt || it->glfmt == glfmt)) { *which = &pk; return &*it; }
        }
        return nullptr;
    }

    // DXT/ATI level (or block-aligned part) -> the texture's ETC2 storage: from a pack when it has the level, else
    // decoded and encoded here (etcpak)
    void upload_block(Tex* t, GLenum target, uint32_t level, uint32_t gl_level, uint32_t x, uint32_t y, uint32_t ww,
                      uint32_t hh, uint32_t row, const uint8_t* data, uint32_t dlen)
    {
        uint32_t lw = t->w >> level ? t->w >> level : 1, lh = t->h >> level ? t->h >> level : 1;
        if (x >= lw || y >= lh) return;
        uint32_t cw = ww < lw - x ? ww : lw - x, ch = hh < lh - y ? hh : lh - y;
        bool whole = !x && !y && cw == lw && ch == lh;
        uint32_t need = texpack::level_bytes(t->fmt, cw, ch);
        if (need > dlen) return;
        const texpack::Entry* e = nullptr;
        const Pack* pk = nullptr;
        uint64_t h = whole ? texpack::hash(data, need) : 0;
        if (whole) e = find(h, lw, lh, t->cfmt, &pk);
        std::vector<uint8_t> rgba;
        auto decoded = [&]() -> std::vector<uint8_t>& {
            if (rgba.empty()) { rgba.resize((size_t)cw * ch * 4); texpack::decode(t->fmt, data, dlen, cw, ch, row, rgba.data()); }
            return rgba;
        };
        if (!t->gl)
        {
            uint32_t f = e ? e->glfmt : 0;
            if (!f)
            {
                f = texpack::GL_ETC2_RGBA8_EAC;
                if (t->fmt == F_DXT1)
                {
                    f = texpack::GL_ETC2_RGB8;
                    auto& px = decoded();
                    for (size_t i = 3; i < px.size(); i += 4) if (px[i] < 255) { f = texpack::GL_ETC2_RGBA8_EAC; break; }
                }
            }
            t->cfmt = f;
            alloc(t, f);
            t->f.swz[0] = GL_RED;                       // (ETC2 data is RGBA already)
        }
        active_unit(0);                                 // uploads go through unit 0
        bind_unit(0, t->target, t->gl);
        std::vector<uint8_t> enc;
        const void* src;
        uint32_t size;
        if (e && e->glfmt == t->cfmt)
        {
            enc.resize(e->size);
            double r0 = gfx_now_ms();
            if (pread(pk->fd, enc.data(), e->size, (off_t)e->offset) != (ssize_t)e->size) return;
            fr_read_ms += gfx_now_ms() - r0; fr_read_bytes += e->size;
            src = enc.data(); size = e->size;
            ++pack_hits;
        }
        else
        {
#ifdef FNV_ETCPAK
            auto t0 = std::chrono::steady_clock::now();
            auto& px = decoded();
            uint32_t pw = (cw + 3) & ~3u, ph = (ch + 3) & ~3u, blocks = (pw / 4) * (ph / 4);
            std::vector<uint8_t> bgra((size_t)pw * ph * 4);
            for (uint32_t yy = 0; yy < ph; ++yy)
                for (uint32_t xx = 0; xx < pw; ++xx)
                {
                    const uint8_t* sp = &px[((size_t)(yy < ch ? yy : ch - 1) * cw + (xx < cw ? xx : cw - 1)) * 4];
                    uint8_t* d = &bgra[((size_t)yy * pw + xx) * 4];
                    d[0] = sp[2]; d[1] = sp[1]; d[2] = sp[0]; d[3] = sp[3];
                }
            bool rgba8 = t->cfmt == texpack::GL_ETC2_RGBA8_EAC;
            enc.resize((size_t)blocks * (rgba8 ? 16 : 8));
            if (rgba8) CompressEtc2Rgba((const uint32_t*)bgra.data(), (uint64_t*)enc.data(), blocks, pw, true);
            else CompressEtc2Rgb((const uint32_t*)bgra.data(), (uint64_t*)enc.data(), blocks, pw, true);
            src = enc.data(); size = (uint32_t)enc.size();
            encode_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            ++pack_misses;
#else
            ++pack_misses;
            return;
#endif
        }
        glCompressedTexSubImage2D(target, gl_level, x, y, cw, ch, t->cfmt, size, src);
    }

    void upload_texture(const uint32_t* w, uint32_t bytes)
    {
        { auto it0 = tex.find(w[0]); if (it0 != tex.end()) it0->second->uploaded_frame = frames; }
        auto it = tex.find(w[0]);
        if (it == tex.end() || (!it->second->gl && !it->second->deferred)) return;
        Tex* t = it->second.get();
        uint32_t face = w[1], level = w[2], x = w[3], y = w[4], ww = w[5], hh = w[6], row = w[7], rows = w[8];
        const uint8_t* data = (const uint8_t*)(w + 9);
        uint32_t dlen = bytes > 36 ? bytes - 36 : 0;
        if (level < t->skip) return;
        uint32_t gl_level = level - t->skip;
        if (gl_level >= t->glevels) return;
        if (t->f.conv == C_DROP) { warn("upload of a format without a GLES equivalent dropped"); return; }
        GLenum target = t->kind == 1 ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + face : t->target;
        if (t->deferred) { upload_block(t, target, level, gl_level, x, y, ww, hh, row, data, dlen); return; }
        active_unit(0);                                 // uploads go through unit 0
        bind_unit(0, t->target, t->gl);
        uint32_t lw = t->w >> level ? t->w >> level : 1, lh = t->h >> level ? t->h >> level : 1;
        std::vector<uint8_t> conv;
        const void* src = data;
        GLenum fmt = t->f.fmt, type = t->f.type;
        uint32_t cw = ww, ch = hh;
        if (t->f.conv == C_BLOCK)
        {
            if (t->kind == 2) return;
            cw = ww < lw - x ? ww : lw - x;
            ch = hh < lh - y ? hh : lh - y;
            if (!cw || !ch || x >= lw || y >= lh) return;
            conv.resize((size_t)cw * ch * 4);
            texpack::decode(t->fmt, data, dlen, cw, ch, row, conv.data());
            src = conv.data(); fmt = GL_RGBA; type = GL_UNSIGNED_BYTE;
            glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        }
        else if (t->f.conv == C_BGRA)
        {
            size_t n = (size_t)ww * hh * (t->kind == 2 ? rows / (hh ? hh : 1) : 1);
            conv.resize(n * 4);
            for (size_t r = 0; r < (size_t)rows; ++r)
                for (uint32_t c = 0; c < ww; ++c)
                {
                    const uint8_t* s = data + r * row + c * 4;
                    uint8_t* d = &conv[(r * ww + c) * 4];
                    if ((size_t)(s - data) + 4 > dlen) break;
                    d[0] = s[2]; d[1] = s[1]; d[2] = s[0]; d[3] = s[3];
                }
            src = conv.data();
            glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        }
        else if (t->f.conv == C_16TO8)
        {
            conv.resize((size_t)ww * rows * 4);
            for (size_t r = 0; r < (size_t)rows; ++r)
                for (uint32_t c = 0; c < ww; ++c)
                {
                    if (r * row + c * 2 + 2 > dlen) break;
                    uint32_t v = data[r * row + c * 2] | (data[r * row + c * 2 + 1] << 8);
                    uint8_t* d = &conv[(r * ww + c) * 4];
                    if (t->fmt == 26) { d[3] = (uint8_t)(((v >> 12) & 15) * 17); d[0] = (uint8_t)(((v >> 8) & 15) * 17); d[1] = (uint8_t)(((v >> 4) & 15) * 17); d[2] = (uint8_t)((v & 15) * 17); }
                    else { d[0] = (uint8_t)(((v >> 10) & 31) * 255 / 31); d[1] = (uint8_t)(((v >> 5) & 31) * 255 / 31); d[2] = (uint8_t)((v & 31) * 255 / 31); d[3] = t->fmt == 25 ? ((v & 0x8000) ? 255 : 0) : 255; }
                }
            src = conv.data(); fmt = GL_RGBA; type = GL_UNSIGNED_BYTE;
            glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        }
        else
        {
            uint32_t bpp = t->f.bpp ? t->f.bpp : 4;
            glPixelStorei(GL_UNPACK_ROW_LENGTH, (GLint)(row / bpp));
            if ((size_t)row * rows > dlen) return;
        }
        if (t->target == GL_TEXTURE_3D)
        {
            uint32_t slices = hh ? rows / hh : 1;
            if (t->f.conv == C_NONE) rows = hh;
            glTexSubImage3D(GL_TEXTURE_3D, gl_level, x, y, 0, cw, ch, slices, fmt, type, src);
        }
        else glTexSubImage2D(target, gl_level, x, y, cw, ch, fmt, type, src);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    }

    void destroy(uint32_t id)
    {
        auto t = tex.find(id);
        if (t != tex.end())
        {
            if (t->second->gl)
            {
                for (int u = 0; u < 32; ++u) if (unit_tex[u] == t->second->gl) unit_tex[u] = 0;
                glDeleteTextures(1, &t->second->gl);
            }
            for (auto it = fbos.begin(); it != fbos.end();)
            {
                bool uses = false;
                for (size_t k = 0; k < it->first.size(); k += 3) uses |= it->first[k] == id;
                if (uses) { if (cur_fbo == it->second) cur_fbo = ~0u; glDeleteFramebuffers(1, &it->second); it = fbos.erase(it); }
                else ++it;
            }
            tex.erase(t);
        }
        auto b = bufs.find(id);
        if (b != bufs.end())
        {
            if (b->second->arena >= 0) sub_free(*b->second);
            else { forget_buffer(b->second->gl); glDeleteBuffers(1, &b->second->gl); }
            bufs.erase(b);
        }
        auto s = shaders.find(id);
        if (s != shaders.end())
        {
            for (auto it = programs.begin(); it != programs.end();)
                if (it->first.first == id || (it->first.second & 0x7fffffffu) == id)
                {
                    if (it->second->prog) { if (cur_prog == it->second->prog) cur_prog = 0; glDeleteProgram(it->second->prog); }
                    if (it->second->pending) pending_programs.erase(it->second->serial);
                    it = programs.erase(it);
                }
                else ++it;
            shaders.erase(s);
        }
        decls.erase(id);
    }

    // ---- buffers ------------------------------------------------------------------------------------------------
    void create_buffer(const uint32_t* w, uint32_t bytes)
    {
        destroy(w[0]);
        auto b = std::make_unique<Buf>();
        b->id = w[0]; b->size = w[1]; b->kind = w[2];
        uint32_t usage = bytes >= 16 ? w[3] : 0x200;   // 0x200 D3DUSAGE_DYNAMIC
        if (suballoc && b->size && b->size <= kSubMax && !(usage & 0x200) && sub_alloc(b->size, b->arena, b->base))
        {
            b->gl = arenas[b->arena].gl;
            bufs[b->id] = std::move(b);
            return;
        }
        glGenBuffers(1, &b->gl);
        glBindBuffer(GL_COPY_WRITE_BUFFER, b->gl);
        glBufferData(GL_COPY_WRITE_BUFFER, b->size ? b->size : 4, nullptr, GL_DYNAMIC_DRAW);
        bufs[b->id] = std::move(b);
    }
    void upload_buffer(const uint32_t* w, uint32_t bytes)
    {
        auto it = bufs.find(w[0]);
        if (it == bufs.end()) return;
        uint32_t off = w[1], size = w[2];
        if (off >= it->second->size) return;
        if (size > it->second->size - off) size = it->second->size - off;
        if (size + 12 > bytes) size = bytes > 12 ? bytes - 12 : 0;
        Buf& b = *it->second;
        if (b.arena >= 0 && size)
        {
            if (off < b.vhi && off + size > b.vlo) sub_move_out(b);       // rewrite: the GPU may still read the old bytes
            else
            {
                glBindBuffer(GL_COPY_WRITE_BUFFER, b.gl);
                if (void* p = glMapBufferRange(GL_COPY_WRITE_BUFFER, b.base + off, size,
                                               GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT | GL_MAP_INVALIDATE_RANGE_BIT))
                {
                    memcpy(p, w + 3, size);
                    glUnmapBuffer(GL_COPY_WRITE_BUFFER);
                }
                b.vlo = std::min(b.vlo, off); b.vhi = std::max(b.vhi, off + size);
                return;
            }
        }
        glBindBuffer(GL_COPY_WRITE_BUFFER, b.gl);
        glBufferSubData(GL_COPY_WRITE_BUFFER, off, size, w + 3);
    }

    // ---- shaders ------------------------------------------------------------------------------------------------
    void create_shader(const uint32_t* w, uint32_t bytes)
    {
        uint32_t id = w[0], stage = w[1], n = w[7];
        char sha[48];
        snprintf(sha, sizeof sha, "%08x%08x%08x%08x%08x", w[2], w[3], w[4], w[5], w[6]);
        destroy(id);
        auto found = by_sha.find(sha);
        if (found != by_sha.end()) { shaders[id] = found->second; return; }
        auto s = std::make_shared<Shader>();
        s->id = id; s->stage = stage;
        if (n + 32 > bytes) n = bytes > 32 ? bytes - 32 : 0;
        s->ok = d3dbc_translate(w + 8, n / 4, s->info);
        if (!s->ok) glog("[gfx] shader %s (%s) not translated: %s\n", sha, stage ? "ps" : "vs", s->info.error.c_str());
        by_sha[sha] = s;
        shaders[id] = s;
    }

    // ---- occlusion culling depth map (pal_occlusion.h) -------------------------------------------------------------
    // The main view's depth, once complete, reduced on the GPU to the farthest depth of each 4x4 block (24 bits in
    // RGB8), read back through a PBO ring and handed to the game thread when the GPU is done (never waited for).
    std::unordered_map<uint32_t, uint32_t> ds_draws;   // draws into each depth surface since its last clear
    GLuint occ_prog = 0, occ_fbo = 0, occ_tex = 0, occ_vao = 0, occ_smp = 0, occ_pbo[3] = {};
    GLsync occ_fence[3] = {};
    uint32_t occ_pframe[3] = {}, occ_pw[3] = {}, occ_ph[3] = {}, occ_psize[3] = {};
    uint32_t occ_w = 0, occ_h = 0, occ_put = 0, occ_done = ~0u, occ_published = 0;
    std::vector<float> occ_tmp;
    std::vector<uint32_t> occ_raw;
    void occ_on_clear(const uint32_t* w)
    {
        if ((w[0] & 2) && !(w[0] & 1)) occ_capture();      // depth-only: the first-person pass starts over the scene
        if (w[0] & 2) ds_draws.erase(ds);
    }
    bool occ_init()
    {
        static const char* vsrc = "#version 300 es\nvoid main() { gl_Position = vec4(float(gl_VertexID == 1) * 4.0 - 1.0, "
                                  "float(gl_VertexID == 2) * 4.0 - 1.0, 0.0, 1.0); }\n";
        static const char* fsrc =
            "#version 300 es\nprecision highp float; precision highp int;\nuniform highp sampler2D d;\nout vec4 o;\n"
            "void main() {\n  ivec2 b = ivec2(gl_FragCoord.xy) * 4, e = textureSize(d, 0) - 1; float m = 0.0;\n"
            "  for (int y = 0; y < 4; ++y) for (int x = 0; x < 4; ++x) m = max(m, texelFetch(d, min(b + ivec2(x, y), e), 0).r);\n"
            "  uint v = uint(clamp(m, 0.0, 1.0) * 16777215.0 + 0.5);\n"
            "  o = vec4(float(v & 255u), float((v >> 8) & 255u), float(v >> 16), 255.0) / 255.0;\n}\n";
        GLuint vs = compile(GL_VERTEX_SHADER, vsrc), fs = compile(GL_FRAGMENT_SHADER, fsrc);
        if (!vs || !fs) return false;
        occ_prog = glCreateProgram();
        glAttachShader(occ_prog, vs); glAttachShader(occ_prog, fs);
        glLinkProgram(occ_prog);
        glDeleteShader(vs); glDeleteShader(fs);
        GLint ok = 0;
        glGetProgramiv(occ_prog, GL_LINK_STATUS, &ok);
        if (!ok) { glog("[gfx] occlusion: depth reduction program failed to link\n"); glDeleteProgram(occ_prog); occ_prog = 0; return false; }
        glUseProgram(occ_prog);
        glUniform1i(glGetUniformLocation(occ_prog, "d"), 0);
        cur_prog = occ_prog;
        glGenFramebuffers(1, &occ_fbo);
        glGenTextures(1, &occ_tex);
        glGenVertexArrays(1, &occ_vao);
        glGenBuffers(3, occ_pbo);
        // a depth texture sampled without comparison is incomplete (reads 0) unless both filters are NEAREST
        glGenSamplers(1, &occ_smp);
        glSamplerParameteri(occ_smp, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glSamplerParameteri(occ_smp, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glSamplerParameteri(occ_smp, GL_TEXTURE_COMPARE_MODE, GL_NONE);
        return true;
    }
    void occ_capture()
    {
        if (occ_done == frames || !ds) return;
        auto n = ds_draws.find(ds);
        if (n == ds_draws.end() || n->second < 100) return;   // not the main view
        auto d = tex.find(ds);
        if (d == tex.end() || !d->second->gl || !d->second->f.depth) return;
        const Tex& dt = *d->second;
        uint32_t W = (dt.gw + 3) / 4, H = (dt.gh + 3) / 4;
        if (dt.gw < 256 || W > PalHiZ::kMaxW || H > PalHiZ::kMaxH) return;
        occ_done = frames;
        if (!occ_prog && !occ_init()) { g_pal_occlusion = false; return; }
        occ_collect();
        if (occ_w != W || occ_h != H)
        {
            active_unit(0);
            glBindTexture(GL_TEXTURE_2D, occ_tex);
            unit_target[0] = GL_TEXTURE_2D; unit_tex[0] = occ_tex;
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, W, H, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glBindFramebuffer(GL_FRAMEBUFFER, occ_fbo);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, occ_tex, 0);
            occ_w = W; occ_h = H;
        }
        glBindFramebuffer(GL_FRAMEBUFFER, occ_fbo);
        cur_fbo = ~0u;
        glViewport(0, 0, W, H);
        gs.vp[0] = -1;
        set_enable(GL_DEPTH_TEST, 0, gs.depth_test);
        set_enable(GL_BLEND, 0, gs.blend);
        set_enable(GL_SCISSOR_TEST, 0, gs.scissor);
        set_enable(GL_CULL_FACE, 0, gs.cull);
        set_enable(GL_STENCIL_TEST, 0, gs.stencil);
        if (gs.cmask != 15) { glColorMask(1, 1, 1, 1); gs.cmask = 15; }
        glUseProgram(occ_prog);
        cur_prog = occ_prog;
        active_unit(0);
        glBindTexture(GL_TEXTURE_2D, dt.gl);
        glBindSampler(0, occ_smp);
        unit_target[0] = GL_TEXTURE_2D; unit_tex[0] = dt.gl; unit_smp[0] = occ_smp;   // the binding cache, kept exact
        glBindVertexArray(occ_vao);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glBindVertexArray(vao);
        uint32_t i = occ_put;
        occ_put = (occ_put + 1) % 3;
        if (occ_fence[i]) { glDeleteSync(occ_fence[i]); occ_fence[i] = 0; }   // never collected: dropped
        glBindBuffer(GL_PIXEL_PACK_BUFFER, occ_pbo[i]);
        if (occ_psize[i] != W * H * 4) { glBufferData(GL_PIXEL_PACK_BUFFER, W * H * 4, nullptr, GL_STREAM_READ); occ_psize[i] = W * H * 4; }
        glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        occ_fence[i] = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        occ_pframe[i] = frames; occ_pw[i] = W; occ_ph[i] = H;
    }
    void occ_collect()
    {
        int best = -1;
        for (int i = 0; i < 3; ++i)
        {
            if (!occ_fence[i]) continue;
            GLenum r = glClientWaitSync(occ_fence[i], 0, 0);
            if (r != GL_ALREADY_SIGNALED && r != GL_CONDITION_SATISFIED) continue;
            if (best < 0 || occ_pframe[i] > occ_pframe[best]) best = i;
        }
        if (best < 0) return;
        for (int i = 0; i < 3; ++i)                         // older ones are of no use now
            if (occ_fence[i] && occ_pframe[i] <= occ_pframe[best] && i != best) { glDeleteSync(occ_fence[i]); occ_fence[i] = 0; }
        uint32_t W = occ_pw[best], H = occ_ph[best];
        glBindBuffer(GL_PIXEL_PACK_BUFFER, occ_pbo[best]);
        const uint8_t* px = (const uint8_t*)glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, W * H * 4, GL_MAP_READ_BIT);
        if (px)
        {
            // the mapping is uncached on the Mali: one bulk copy out, then decode (byte loads straight from the
            // mapping were ~10% of the renderer thread in the saloon)
            occ_raw.resize(W * H);
            memcpy(occ_raw.data(), px, W * H * 4);
            glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
            occ_tmp.resize(W * H);
            for (uint32_t k = 0; k < W * H; ++k) occ_tmp[k] = (occ_raw[k] & 0xffffffu) * (1.0f / 16777215.0f);
            uint32_t q = g_pal_hiz.seq.load(std::memory_order_relaxed);
            g_pal_hiz.seq.store(q + 1, std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_release);
            g_pal_hiz.frame = occ_pframe[best]; g_pal_hiz.w = W; g_pal_hiz.h = H;
            memcpy(g_pal_hiz.z, occ_tmp.data(), W * H * sizeof(float));
            g_pal_hiz.seq.store(q + 2, std::memory_order_release);
            static const uint32_t dump_at = getenv("FNV_OCC_DUMP") ? (uint32_t)atoi(getenv("FNV_OCC_DUMP")) : 0;
            if (dump_at && occ_pframe[best] >= dump_at && occ_pframe[best] < dump_at + 4)
            {                                                   // FNV_OCC_DUMP=<frame>: the map as /tmp/occ_<frame>.pgm (near dark)
                char fn[64];
                snprintf(fn, sizeof fn, "/tmp/occ_%u.pgm", occ_pframe[best]);
                if (FILE* f = fopen(fn, "wb"))
                {
                    fprintf(f, "P5 %u %u 255\n", W, H);
                    for (uint32_t k = 0; k < W * H; ++k)
                    {
                        float d = 5.f / (1.f - occ_tmp[k] + 1e-7f);     // ~view depth for near 5
                        int v = (int)(log2f(d < 1 ? 1 : d) * 14.f);
                        fputc(occ_tmp[k] >= 0.99999f ? 255 : v > 254 ? 254 : v, f);
                    }
                    fclose(f);
                }
            }
            if (!occ_published++) glog("[gfx] occlusion: first depth map %ux%u (frame %u, published at %u)\n", W, H, occ_pframe[best], frames);
        }
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        glDeleteSync(occ_fence[best]); occ_fence[best] = 0;
    }

    GLuint compile(GLenum type, const std::string& src)
    {
        GLuint s = glCreateShader(type);
        const char* p = src.c_str();
        glShaderSource(s, 1, &p, nullptr);
        glCompileShader(s);
        GLint ok = 0;
        glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
        if (!ok)
        {
            char logb[2048] = {};
            glGetShaderInfoLog(s, sizeof logb, nullptr, logb);
            glog("[gfx] %s shader compile failed: %s\n", type == GL_VERTEX_SHADER ? "vertex" : "fragment", logb);
            glDeleteShader(s);
            return 0;
        }
        return s;
    }

    // ---- program binary cache (FNV_SHADER_CACHE, default ./shadercache; "none" off) ----------------------------------
    // The Mali compiler takes ~1 s per program on these cores, synchronously on the first draw that needs it: opening
    // the Pip-Boy (16 new programs) stalled 17 s, and new programs while walking are traversal stutter. Linked
    // programs are saved with glGetProgramBinary under a hash of both sources and the driver's version, and loaded
    // with glProgramBinary next time (milliseconds).
    std::string cache_dir;
    bool cache_init = false, cache_on = false;
    uint32_t cache_hits = 0, cache_misses = 0;
    double compile_ms = 0, load_ms = 0;
    static uint64_t fnv1a(const std::string& a, uint64_t h = 1469598103934665603ull)
    {
        for (unsigned char c : a) { h ^= c; h *= 1099511628211ull; }
        return h;
    }
    std::string gl_version;
    void cache_setup()                   // renderer thread (before the shader thread starts)
    {
        if (cache_init) return;
        cache_init = true;
        const char* d = getenv("FNV_SHADER_CACHE");
        cache_dir = d ? d : "shadercache";
        cache_on = cache_dir != "none";
        if (cache_on) mkdir(cache_dir.c_str(), 0755);
        gl_version = std::string((const char*)glGetString(GL_RENDERER)) + (const char*)glGetString(GL_VERSION);
    }
    GLuint cached_program(const std::string& vsrc, const std::string& fsrc)
    {
        cache_setup();
        const std::string& ver = gl_version;
        uint64_t h = fnv1a(fsrc, fnv1a(vsrc + '\1', fnv1a(ver + '\1')));
        char name[64];
        snprintf(name, sizeof name, "/%016llx.bin", (unsigned long long)h);
        std::string path = cache_dir + name;
        if (cache_on)
            if (FILE* f = fopen(path.c_str(), "rb"))
            {
                uint32_t fmt = 0;
                std::vector<uint8_t> bin;
                if (fread(&fmt, 4, 1, f) == 1)
                {
                    fseek(f, 0, SEEK_END);
                    long n = ftell(f) - 4;
                    fseek(f, 4, SEEK_SET);
                    if (n > 0) { bin.resize((size_t)n); if (fread(bin.data(), 1, bin.size(), f) != bin.size()) bin.clear(); }
                }
                fclose(f);
                if (!bin.empty())
                {
                    double l0 = gfx_now_ms();
                    GLuint prog = glCreateProgram();
                    glProgramBinary(prog, fmt, bin.data(), (GLsizei)bin.size());
                    GLint ok = 0;
                    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
                    double took = gfx_now_ms() - l0;
                    load_ms += took;
                    if (took > 100) glog("[gfx] program %016llx: loading the cached binary took %.0f ms\n", (unsigned long long)h, took);
                    if (ok) { ++cache_hits; return prog; }
                    glDeleteProgram(prog);                 // stale (driver changed): compile and overwrite
                }
            }
        double t0 = gfx_now_ms();
        GLuint vsh = compile(GL_VERTEX_SHADER, vsrc), fsh = compile(GL_FRAGMENT_SHADER, fsrc);
        if (!vsh || !fsh) { if (vsh) glDeleteShader(vsh); if (fsh) glDeleteShader(fsh); return 0; }
        GLuint prog = glCreateProgram();
        glAttachShader(prog, vsh);
        glAttachShader(prog, fsh);
        if (cache_on) glProgramParameteri(prog, GL_PROGRAM_BINARY_RETRIEVABLE_HINT, GL_TRUE);
        glLinkProgram(prog);
        glDeleteShader(vsh);
        glDeleteShader(fsh);
        GLint ok = 0;
        glGetProgramiv(prog, GL_LINK_STATUS, &ok);
        if (!ok)
        {
            char logb[2048] = {};
            glGetProgramInfoLog(prog, sizeof logb, nullptr, logb);
            glog("[gfx] link failed: %s\n", logb);
            glDeleteProgram(prog);
            return 0;
        }
        ++cache_misses;
        double took = gfx_now_ms() - t0;
        compile_ms += took;
        bool saved = false;
        if (cache_on)
        {
            GLint n = 0;
            glGetProgramiv(prog, GL_PROGRAM_BINARY_LENGTH, &n);
            if (n > 0)
            {
                std::vector<uint8_t> bin((size_t)n);
                GLenum fmt = 0;
                GLsizei got = 0;
                glGetProgramBinary(prog, n, &got, &fmt, bin.data());
                std::string tmp = path + ".tmp";
                if (got > 0)
                    if (FILE* f = fopen(tmp.c_str(), "wb"))
                    {
                        uint32_t f32 = fmt;
                        bool w = fwrite(&f32, 4, 1, f) == 1 && fwrite(bin.data(), 1, (size_t)got, f) == (size_t)got;
                        fclose(f);
                        if (w) saved = rename(tmp.c_str(), path.c_str()) == 0; else remove(tmp.c_str());
                    }
                if (!saved) glog("[gfx] program %016llx: no binary to cache (length %d, got %d, error %#x)\n",
                                 (unsigned long long)h, n, got, glGetError());
            }
            else glog("[gfx] program %016llx: binary length %d\n", (unsigned long long)h, n);
        }
        if (took > 300)
            glog("[gfx] program %016llx took %.0f ms to compile (vs %zu, ps %zu chars)%s\n", (unsigned long long)h, took,
                 vsrc.size(), fsrc.size(), saved ? "" : ", not cached");
        if (getenv("FNV_SHADER_DUMP") && took > 300)
            if (FILE* f = fopen((cache_dir + name + std::string(".glsl")).c_str(), "w"))
            { fprintf(f, "%s\n//----- fragment\n%s", vsrc.c_str(), fsrc.c_str()); fclose(f); }
        return prog;
    }

    // `alpha_test`: the variant with the alpha-test discard. Without it the pixel shader has no discard (unless the
    // game's own texkill), which keeps the Mali's early depth test and forward pixel kill working: measured, the
    // discard in every shader cost most of the frame.
    Program* program(uint32_t vsid, uint32_t psid, bool alpha_test)
    {
        auto key = std::make_pair(vsid, psid | (alpha_test ? 0x80000000u : 0u));
        auto it = programs.find(key);
        if (it != programs.end()) return it->second.get();
        auto p = std::make_unique<Program>();
        Program* pr = p.get();
        programs[key] = std::move(p);
        auto v = shaders.find(vsid), f = shaders.find(psid);
        if (v == shaders.end() || f == shaders.end() || !v->second->ok || !f->second->ok) return pr;
        pr->vs = v->second; pr->ps = f->second;
        std::string vsrc = d3dbc_link_vs(pr->vs->info, pr->ps->info);
        if (debug_mode & 8)                              // positions ignored: a full-screen triangle per draw
        {
            size_t a = vsrc.rfind("    gl_Position = ");
            if (a != std::string::npos)
            {
                size_t e = vsrc.find('\n', a);
                vsrc.replace(a, e - a, "    gl_Position = vec4(float(gl_VertexID % 3 == 1) * 4.0 - 1.0, float(gl_VertexID % 3 == 2) * 4.0 - 1.0, 0.0, 1.0);");
            }
        }
        std::string fsrc = pr->ps->info.glsl;
        if (mediump_ps)                                  // FNV_GFX_MEDIUMP: fp16 pixel arithmetic (Mali: twice the rate)
        {
            size_t a = fsrc.find("precision highp float;");
            if (a != std::string::npos) fsrc.replace(a, 22, "precision mediump float;");
        }
        if (!alpha_test)
        {
            size_t d = fsrc.find("    if (!pass) discard;");
            if (d != std::string::npos) fsrc.replace(d, 23, "");
            size_t b = fsrc.find("    bool pass = ");
            if (b != std::string::npos) fsrc.erase(b, fsrc.find('\n', b) + 1 - b);
        }
        if (debug_mode & 128)                            // FNV_GFX_DEBUG 128: trivial pixel shader, all else kept
            fsrc = "#version 300 es\nprecision mediump float;\nlayout(location = 0) out vec4 frag_0;\nvoid main() { frag_0 = vec4(0.5); }\n";
        if (debug_mode & 4096)                           // 4096: a pixel shader that only reads the same varyings
        {
            std::string ins, sum = "vec4(0.0)";
            for (size_t k = 0; (k = fsrc.find("\nin vec4 ", k)) != std::string::npos; ++k)
            {
                size_t e = fsrc.find(';', k);
                std::string nm = fsrc.substr(k + 9, e - k - 9);
                ins += "in vec4 " + nm + ";\n";
                sum += " + " + nm;
            }
            fsrc = "#version 300 es\nprecision mediump float;\n" + ins + "layout(location = 0) out vec4 frag_0;\nvoid main() { frag_0 = " + sum +
                   " * 0.01; }\n";
        }
        if (debug_mode & 1)                              // FNV_GFX_DEBUG: every pixel magenta (geometry check)
        {
            size_t a = fsrc.find("    frag_0 = oC0;");
            if (a != std::string::npos) fsrc.replace(a, 17, "    frag_0 = vec4(1.0, 0.0, 1.0, 1.0);");
            size_t d = fsrc.find("    if (!pass) discard;");
            if (d != std::string::npos) fsrc.replace(d, 23, "");
        }
        if (async_ready())
        {
            pr->pending = true;
            pr->serial = ++program_serial;
            pending_programs[pr->serial] = pr;
            std::lock_guard<std::mutex> lk(job_mx);
            jobs.push_back({pr->serial, std::move(vsrc), std::move(fsrc), 0});
            job_cv.notify_one();
            return pr;
        }
        GLuint prog = cached_program(vsrc, fsrc);
        if (!prog) return pr;
        setup_program(pr, prog);
        return pr;
    }

    // ---- asynchronous programs (FNV_SHADER_ASYNC, default on): a second GL context sharing objects with this one,
    // current on a shader thread, compiles (or loads from the cache) and links; the draws that need a program not ready
    // yet are skipped (missing for a few frames the first time instead of a stall: the Mali compiler blocked the
    // renderer for seconds on new areas and menus). Results are matched by serial (a program can be destroyed first).
    struct Job { uint64_t serial; std::string vsrc, fsrc; GLuint prog; };
    std::mutex job_mx;
    std::condition_variable job_cv;
    std::deque<Job> jobs, done;
    std::unordered_map<uint64_t, Program*> pending_programs;
    uint64_t program_serial = 0;
    int async_state = 0;            // 0 untried, 1 running, -1 off
    uint32_t skipped_pending = 0, skipped_pending_total = 0;
    EGLDisplay egl_dpy = EGL_NO_DISPLAY;
    EGLContext egl_shared = EGL_NO_CONTEXT;
    EGLSurface egl_pbuf = EGL_NO_SURFACE;

    bool async_ready()
    {
        if (async_state) return async_state > 0;
        async_state = -1;
        if (getenv("FNV_SHADER_ASYNC") && !atoi(getenv("FNV_SHADER_ASYNC"))) return false;
        egl_dpy = eglGetCurrentDisplay();
        EGLContext main_ctx = eglGetCurrentContext();
        if (egl_dpy == EGL_NO_DISPLAY || main_ctx == EGL_NO_CONTEXT) { glog("[gfx] async shaders: no EGL context\n"); return false; }
        EGLint cfg_id = 0, n = 0;
        eglQueryContext(egl_dpy, main_ctx, EGL_CONFIG_ID, &cfg_id);
        EGLint want[] = {EGL_CONFIG_ID, cfg_id, EGL_NONE};
        EGLConfig cfg;
        if (!eglChooseConfig(egl_dpy, want, &cfg, 1, &n) || n < 1) { glog("[gfx] async shaders: no config\n"); return false; }
        EGLint attrs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
        egl_shared = eglCreateContext(egl_dpy, cfg, main_ctx, attrs);
        if (egl_shared == EGL_NO_CONTEXT) { glog("[gfx] async shaders: eglCreateContext failed %#x\n", eglGetError()); return false; }
        const char* ext = eglQueryString(egl_dpy, EGL_EXTENSIONS);
        bool surfaceless = ext && strstr(ext, "EGL_KHR_surfaceless_context");
        if (!surfaceless)
        {
            // a 1x1 pbuffer with a config of the same kind (the window's may lack the pbuffer bit)
            EGLint pa[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, 0x40 /*EGL_OPENGL_ES3_BIT*/, EGL_NONE};
            EGLConfig pc;
            if (eglChooseConfig(egl_dpy, pa, &pc, 1, &n) && n > 0)
            {
                EGLint sa[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
                egl_pbuf = eglCreatePbufferSurface(egl_dpy, pc, sa);
            }
            if (egl_pbuf == EGL_NO_SURFACE)
            {
                glog("[gfx] async shaders: no surfaceless context and no pbuffer\n");
                eglDestroyContext(egl_dpy, egl_shared);
                return false;
            }
        }
        cache_setup();
        std::thread([this] { shader_thread(); }).detach();
        async_state = 1;
        glog("[gfx] async shaders on (%s)\n", surfaceless ? "surfaceless" : "pbuffer");
        return true;
    }

    void shader_thread()
    {
        pthread_setname_np(pthread_self(), "gfx-shaders");
        if (!eglMakeCurrent(egl_dpy, egl_pbuf, egl_pbuf, egl_shared))
            glog("[gfx] async shaders: eglMakeCurrent failed %#x\n", eglGetError());
        for (;;)
        {
            Job j;
            {
                std::unique_lock<std::mutex> lk(job_mx);
                job_cv.wait(lk, [this] { return !jobs.empty(); });
                j = std::move(jobs.front());
                jobs.pop_front();
            }
            j.prog = cached_program(j.vsrc, j.fsrc);
            glFinish();                          // complete before the renderer's context uses it
            j.vsrc.clear(); j.fsrc.clear();
            std::lock_guard<std::mutex> lk(job_mx);
            done.push_back(std::move(j));
        }
    }

    // renderer thread, once per frame: install the programs the shader thread finished
    void collect_programs()
    {
        if (async_state <= 0) return;
        std::deque<Job> got;
        { std::lock_guard<std::mutex> lk(job_mx); got.swap(done); }
        for (Job& j : got)
        {
            auto it = pending_programs.find(j.serial);
            if (it == pending_programs.end()) { if (j.prog) glDeleteProgram(j.prog); continue; }   // destroyed meanwhile
            Program* pr = it->second;
            pending_programs.erase(it);
            pr->pending = false;
            if (j.prog) setup_program(pr, j.prog);
        }
    }

    void setup_program(Program* pr, GLuint prog)
    {
        pr->prog = prog;
        pr->ok = true;
        glUseProgram(prog);
        cur_prog = prog;
        pr->vc = glGetUniformLocation(prog, "vc");
        pr->pc = glGetUniformLocation(prog, "pc");
        auto seq = [&](const char* name, GLint base, int n) {
            if (base < 0 || n < 1) return false;
            if (n == 1) return true;
            return glGetUniformLocation(prog, (std::string(name) + "[1]").c_str()) == base + 1 &&
                   glGetUniformLocation(prog, (std::string(name) + "[" + std::to_string(n - 1) + "]").c_str()) == base + n - 1;
        };
        pr->vc_seq = seq("vc", pr->vc, pr->vs->info.const_count);
        pr->pc_seq = seq("pc", pr->pc, pr->ps->info.const_count);
        pr->vci = glGetUniformLocation(prog, "vci");
        pr->pci = glGetUniformLocation(prog, "pci");
        pr->vcb = glGetUniformLocation(prog, "vcb");
        pr->pcb = glGetUniformLocation(prog, "pcb");
        pr->bgra = glGetUniformLocation(prog, "u_bgra");
        pr->afunc = glGetUniformLocation(prog, "u_alpha_func");
        pr->aref = glGetUniformLocation(prog, "u_alpha_ref");
        for (auto& s : pr->ps->info.samplers)
        {
            GLint loc = glGetUniformLocation(prog, ("s" + std::to_string(s.reg)).c_str());
            if (loc >= 0) glUniform1i(loc, s.reg);
        }
        for (auto& s : pr->vs->info.samplers)
        {
            GLint loc = glGetUniformLocation(prog, ("vs_s" + std::to_string(s.reg)).c_str());
            if (loc >= 0 && 16 + s.reg < max_units) glUniform1i(loc, 16 + s.reg);
        }
    }

    // ---- render targets -----------------------------------------------------------------------------------------
    // binds the framebuffer for the current targets; false if nothing can be drawn into
    bool bind_targets(uint32_t* out_w, uint32_t* out_h)
    {
        std::vector<uint32_t> key;
        uint32_t w = 0, h = 0;
        int ncolor = 0;
        for (int i = 0; i < 4; ++i)
        {
            auto it = tex.find(rt[i].id);
            if (!rt[i].id || it == tex.end() || !it->second->gl || it->second->f.depth || !it->second->f.renderable)
            {
                key.push_back(0); key.push_back(0); key.push_back(0);
                continue;
            }
            Tex* t = it->second.get();
            key.push_back(rt[i].id); key.push_back(rt[i].face); key.push_back(rt[i].level);
            if (!w) { w = t->gw >> rt[i].level; h = t->gh >> rt[i].level; if (!w) w = 1; if (!h) h = 1; }
            ncolor = i + 1;
        }
        auto dt = tex.find(ds);
        bool depth = ds && dt != tex.end() && dt->second->gl && dt->second->f.depth;
        key.push_back(depth ? ds : 0); key.push_back(0); key.push_back(0);
        if (!ncolor && !depth) return false;
        if (!w && depth) { w = dt->second->gw; h = dt->second->gh; }
        *out_w = w; *out_h = h;
        GLuint fbo;
        auto f = fbos.find(key);
        if (f != fbos.end()) fbo = f->second;
        else
        {
            glGenFramebuffers(1, &fbo);
            glBindFramebuffer(GL_FRAMEBUFFER, fbo);
            GLenum bufs_[4] = {GL_NONE, GL_NONE, GL_NONE, GL_NONE};
            for (int i = 0; i < 4; ++i)
            {
                if (!key[i * 3]) continue;
                Tex* t = tex[key[i * 3]].get();
                GLenum tgt = t->kind == 1 ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + key[i * 3 + 1] : GL_TEXTURE_2D;
                glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0 + i, tgt, t->gl, key[i * 3 + 2]);
                bufs_[i] = GL_COLOR_ATTACHMENT0 + i;
            }
            glDrawBuffers(ncolor ? ncolor : 1, bufs_);
            if (depth)
            {
                Tex* d = dt->second.get();
                if (ncolor && (d->gw < w || d->gh < h))
                {
                    // a depth surface smaller than the colour target: GLES renders the intersection only, so use
                    // a matching substitute (renderer.js substituteDepth)
                    GLuint& rb = sub_depth[{w, h}];
                    if (!rb)
                    {
                        glGenRenderbuffers(1, &rb);
                        glBindRenderbuffer(GL_RENDERBUFFER, rb);
                        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, w, h);
                    }
                    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, rb);
                }
                else glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, d->gl, 0);
            }
            GLenum st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
            if (st != GL_FRAMEBUFFER_COMPLETE)
            {
                char b[160];
                snprintf(b, sizeof b, "framebuffer incomplete (%04x): colour fmt %u, depth %s", st,
                         ncolor ? tex[key[0] ? key[0] : key[3]]->fmt : 0, depth ? "yes" : "no");
                warn(b);
            }
            fbos[key] = fbo;
            cur_fbo = fbo;
        }
        if (cur_fbo != fbo) { glBindFramebuffer(GL_FRAMEBUFFER, fbo); cur_fbo = fbo; }
        return true;
    }

    // ---- state ----------------------------------------------------------------------------------------------------
    int cur_unit = -1;
    void active_unit(int u) { if (cur_unit != u) { glActiveTexture(GL_TEXTURE0 + u); cur_unit = u; } }
    void bind_unit(int u, GLenum target, GLuint t)
    {
        if (unit_target[u] != target || unit_tex[u] != t)
        {
            active_unit(u);
            if (unit_target[u] && unit_target[u] != target) glBindTexture(unit_target[u], 0);
            glBindTexture(target, t);
            unit_target[u] = target; unit_tex[u] = t;
        }
    }

    GLuint sampler_for(int stage, bool depth)
    {
        const uint32_t* s = ss[stage];
        std::vector<uint32_t> key = {s[1], s[2], s[3], s[5], s[6], s[7], s[9], depth};
        auto it = samplers.find(key);
        if (it != samplers.end()) return it->second;
        GLuint smp;
        glGenSamplers(1, &smp);
        glSamplerParameteri(smp, GL_TEXTURE_WRAP_S, address(s[1]));
        glSamplerParameteri(smp, GL_TEXTURE_WRAP_T, address(s[2]));
        glSamplerParameteri(smp, GL_TEXTURE_WRAP_R, address(s[3]));
        bool lin_mag = s[5] >= 2 && !depth, lin_min = s[6] >= 2 && !depth;
        glSamplerParameteri(smp, GL_TEXTURE_MAG_FILTER, lin_mag ? GL_LINEAR : GL_NEAREST);
        GLenum minf;
        if (s[7] == 0 || depth) minf = lin_min ? GL_LINEAR : GL_NEAREST;
        else if (s[7] == 1) minf = lin_min ? GL_LINEAR_MIPMAP_NEAREST : GL_NEAREST_MIPMAP_NEAREST;
        else minf = lin_min ? GL_LINEAR_MIPMAP_LINEAR : GL_NEAREST_MIPMAP_LINEAR;
        glSamplerParameteri(smp, GL_TEXTURE_MIN_FILTER, minf);
        if (s[9]) glSamplerParameterf(smp, GL_TEXTURE_MIN_LOD, (float)s[9]);
        samplers[key] = smp;
        return smp;
    }

    struct GlState
    {
        int depth_test = -1, depth_write = -1, blend = -1, cull = -1, scissor = -1, stencil = -1, poly = -1;
        GLenum depth_func = 0, cull_face = 0;
        GLenum bsrc = 0, bdst = 0, bsrca = 0, bdsta = 0, bop = 0, bopa = 0;
        uint32_t cmask = 99, bfactor = 1;
        int32_t vp[4] = {-1, -1, -1, -1}, sc[4] = {-1, -1, -1, -1};
        float zr[2] = {-1, -1};
        uint32_t st[16] = {};
        bool st_valid = false;
        float pofs[2] = {0, 0};
    } gs;

    void set_enable(GLenum cap, int on, int& cache)
    {
        if (cache == on) return;
        if (on) glEnable(cap); else glDisable(cap);
        cache = on;
    }

    void apply_states(uint32_t tw, uint32_t th)
    {
        bool has_depth = ds != 0;
        set_enable(GL_DEPTH_TEST, has_depth && rs[RS_ZENABLE] && !(debug_mode & 1) ? 1 : 0, gs.depth_test);
        int dw = has_depth && rs[RS_ZWRITEENABLE] ? 1 : 0;
        if (gs.depth_write != dw) { glDepthMask(dw ? GL_TRUE : GL_FALSE); gs.depth_write = dw; }
        GLenum df = cmp_func(rs[RS_ZFUNC]);
        if (gs.depth_func != df) { glDepthFunc(df); gs.depth_func = df; }
        uint32_t cm = rs[RS_COLORWRITEENABLE] & 15;
        if (gs.cmask != cm) { glColorMask(cm & 1, (cm >> 1) & 1, (cm >> 2) & 1, (cm >> 3) & 1); gs.cmask = cm; }
        int blend = rs[RS_ALPHABLENDENABLE] ? 1 : 0;
        set_enable(GL_BLEND, blend, gs.blend);
        if (blend)
        {
            GLenum s = blend_factor(rs[RS_SRCBLEND]), d = blend_factor(rs[RS_DESTBLEND]);
            if (rs[RS_SRCBLEND] == 12) d = GL_ONE_MINUS_SRC_ALPHA;
            if (rs[RS_SRCBLEND] == 13) d = GL_SRC_ALPHA;
            GLenum sa = s, da = d, op = blend_op(rs[RS_BLENDOP]), opa = op;
            if (rs[RS_SEPARATEALPHABLENDENABLE])
            {
                sa = blend_factor(rs[RS_SRCBLENDALPHA]); da = blend_factor(rs[RS_DESTBLENDALPHA]); opa = blend_op(rs[RS_BLENDOPALPHA]);
            }
            if (s != gs.bsrc || d != gs.bdst || sa != gs.bsrca || da != gs.bdsta)
            {
                glBlendFuncSeparate(s, d, sa, da);
                gs.bsrc = s; gs.bdst = d; gs.bsrca = sa; gs.bdsta = da;
            }
            if (op != gs.bop || opa != gs.bopa) { glBlendEquationSeparate(op, opa); gs.bop = op; gs.bopa = opa; }
            uint32_t bf = rs[RS_BLENDFACTOR];
            if (bf != gs.bfactor)
            {
                glBlendColor(((bf >> 16) & 255) / 255.f, ((bf >> 8) & 255) / 255.f, (bf & 255) / 255.f, (bf >> 24) / 255.f);
                gs.bfactor = bf;
            }
        }
        // cull: D3D CULL_CCW (3) culls D3D's counter-clockwise faces = GL back faces (D3D front = GL front, see top)
        uint32_t cull = rs[RS_CULLMODE];
        if (debug_mode & 2) cull = 1;
        set_enable(GL_CULL_FACE, cull == 2 || cull == 3 ? 1 : 0, gs.cull);
        if (cull == 2 || cull == 3)
        {
            GLenum cf = cull == 3 ? GL_BACK : GL_FRONT;
            if (gs.cull_face != cf) { glCullFace(cf); gs.cull_face = cf; }
        }
        // stencil
        int st = has_depth && rs[RS_STENCILENABLE] ? 1 : 0;
        set_enable(GL_STENCIL_TEST, st, gs.stencil);
        if (st)
        {
            uint32_t v[16] = {rs[RS_STENCILFUNC], rs[RS_STENCILREF], rs[RS_STENCILMASK], rs[RS_STENCILWRITEMASK],
                              rs[RS_STENCILFAIL], rs[RS_STENCILZFAIL], rs[RS_STENCILPASS], rs[RS_TWOSIDEDSTENCILMODE],
                              rs[RS_CCW_STENCILFUNC], rs[RS_CCW_STENCILFAIL], rs[RS_CCW_STENCILZFAIL], rs[RS_CCW_STENCILPASS]};
            if (!gs.st_valid || memcmp(v, gs.st, sizeof v))
            {
                memcpy(gs.st, v, sizeof v);
                gs.st_valid = true;
                bool two = rs[RS_TWOSIDEDSTENCILMODE] != 0;
                glStencilFuncSeparate(GL_FRONT, cmp_func(v[0]), (GLint)(v[1] & 255), v[2]);
                glStencilOpSeparate(GL_FRONT, stencil_op(v[4]), stencil_op(v[5]), stencil_op(v[6]));
                glStencilFuncSeparate(GL_BACK, cmp_func(two ? v[8] : v[0]), (GLint)(v[1] & 255), v[2]);
                glStencilOpSeparate(GL_BACK, stencil_op(two ? v[9] : v[4]), stencil_op(two ? v[10] : v[5]), stencil_op(two ? v[11] : v[6]));
                glStencilMask(v[3]);
            }
        }
        // depth bias
        float bias = fl(rs[RS_DEPTHBIAS]), slope = fl(rs[RS_SLOPESCALEDEPTHBIAS]);
        int poly = bias != 0 || slope != 0;
        set_enable(GL_POLYGON_OFFSET_FILL, poly, gs.poly);
        if (poly && (gs.pofs[0] != slope || gs.pofs[1] != bias))
        {
            glPolygonOffset(slope, bias * 16777216.f);
            gs.pofs[0] = slope; gs.pofs[1] = bias;
        }
        // viewport (D3D top-left coordinates work directly: see the file comment) and scissor
        int32_t vp[4] = {viewport[0], viewport[1], viewport[2], viewport[3]};
        if (memcmp(vp, gs.vp, sizeof vp)) { glViewport(vp[0], vp[1], vp[2], vp[3]); memcpy(gs.vp, vp, sizeof vp); }
        if (gs.zr[0] != zmin || gs.zr[1] != zmax) { glDepthRangef(zmin, zmax); gs.zr[0] = zmin; gs.zr[1] = zmax; }
        int sc = rs[RS_SCISSORTESTENABLE] && !(debug_mode & 4) ? 1 : 0;
        if (debug_mode & 256) { set_enable(GL_SCISSOR_TEST, 1, gs.scissor); glScissor(0, 0, 1, 1); gs.sc[0] = -1; return; }
        set_enable(GL_SCISSOR_TEST, sc, gs.scissor);
        if (sc)
        {
            int32_t r[4] = {scissor[0], scissor[1], scissor[2] - scissor[0], scissor[3] - scissor[1]};
            if (r[2] < 0) r[2] = 0;
            if (r[3] < 0) r[3] = 0;
            if (memcmp(r, gs.sc, sizeof r)) { glScissor(r[0], r[1], r[2], r[3]); memcpy(gs.sc, r, sizeof r); }
        }
        (void)tw; (void)th;
    }

    // ---- vertex input ---------------------------------------------------------------------------------------------
    static void decl_type(uint32_t t, GLint* size, GLenum* type, GLboolean* norm, uint32_t* bytes, bool* bgra)
    {
        *bgra = false; *norm = GL_FALSE;
        switch (t)
        {
        case 0: *size = 1; *type = GL_FLOAT; *bytes = 4; break;
        case 1: *size = 2; *type = GL_FLOAT; *bytes = 8; break;
        case 2: *size = 3; *type = GL_FLOAT; *bytes = 12; break;
        case 3: *size = 4; *type = GL_FLOAT; *bytes = 16; break;
        case 4: *size = 4; *type = GL_UNSIGNED_BYTE; *norm = GL_TRUE; *bytes = 4; *bgra = true; break;   // D3DCOLOR
        case 5: *size = 4; *type = GL_UNSIGNED_BYTE; *bytes = 4; break;
        case 6: *size = 2; *type = GL_SHORT; *bytes = 4; break;
        case 7: *size = 4; *type = GL_SHORT; *bytes = 8; break;
        case 8: *size = 4; *type = GL_UNSIGNED_BYTE; *norm = GL_TRUE; *bytes = 4; break;
        case 9: *size = 2; *type = GL_SHORT; *norm = GL_TRUE; *bytes = 4; break;
        case 10: *size = 4; *type = GL_SHORT; *norm = GL_TRUE; *bytes = 8; break;
        case 11: *size = 2; *type = GL_UNSIGNED_SHORT; *norm = GL_TRUE; *bytes = 4; break;
        case 12: *size = 4; *type = GL_UNSIGNED_SHORT; *norm = GL_TRUE; *bytes = 8; break;
        case 13: *size = 4; *type = GL_UNSIGNED_INT_2_10_10_10_REV; *bytes = 4; break;
        case 14: *size = 4; *type = GL_INT_2_10_10_10_REV; *norm = GL_TRUE; *bytes = 4; break;
        case 15: *size = 2; *type = GL_HALF_FLOAT; *bytes = 4; break;
        case 16: *size = 4; *type = GL_HALF_FLOAT; *bytes = 8; break;
        default: *size = 4; *type = GL_FLOAT; *bytes = 16; break;
        }
    }

    const std::vector<Elem>* elements()
    {
        if (decl)
        {
            auto it = decls.find(decl);
            return it == decls.end() ? nullptr : &it->second;
        }
        auto it = fvf_decls.find(fvf);
        if (it != fvf_decls.end()) return &it->second;
        std::vector<Elem> el;
        uint32_t off = 0, pos = fvf & 0x400e;
        if (pos == 0x004) { el.push_back({0, off, 3, 9, 0}); off += 16; }
        else if (pos)
        {
            el.push_back({0, off, pos == 0x4002 ? 3u : 2u, 0, 0});
            off += pos == 0x4002 ? 16 : 12;
            uint32_t betas = pos >= 0x006 && pos <= 0x00e ? (pos - 0x004) / 2 : 0;
            if (betas) { el.push_back({0, off, (betas < 4 ? betas : 4) - 1, 1, 0}); off += 4 * betas; }
        }
        if (fvf & 0x010) { el.push_back({0, off, 2, 3, 0}); off += 12; }
        if (fvf & 0x020) { el.push_back({0, off, 0, 4, 0}); off += 4; }
        if (fvf & 0x040) { el.push_back({0, off, 4, 10, 0}); off += 4; }
        if (fvf & 0x080) { el.push_back({0, off, 4, 10, 1}); off += 4; }
        uint32_t ntex = (fvf >> 8) & 15;
        for (uint32_t i = 0; i < ntex; ++i)
        {
            uint32_t f = (fvf >> (16 + 2 * i)) & 3, comps = f == 0 ? 2 : f == 1 ? 3 : f == 2 ? 4 : 1;
            el.push_back({0, off, comps - 1, 5, i});
            off += 4 * comps;
        }
        return &(fvf_decls[fvf] = el);
    }

    // ---- draws ----------------------------------------------------------------------------------------------------
    static uint32_t prim_count_to_vertices(uint32_t prim, uint32_t pc)
    {
        switch (prim) { case 1: return pc; case 2: return pc * 2; case 3: return pc + 1; case 4: return pc * 3;
                        case 5: case 6: return pc + 2; default: return 0; }
    }
    static GLenum prim_mode(uint32_t p)
    {
        switch (p) { case 1: return GL_POINTS; case 2: return GL_LINES; case 3: return GL_LINE_STRIP; case 5: return GL_TRIANGLE_STRIP;
                     case 6: return GL_TRIANGLE_FAN; default: return GL_TRIANGLES; }
    }

    uint32_t up_put(GLuint buf, uint32_t& off, const void* data, uint32_t n)
    {
        uint32_t a = (off + 15) & ~15u;
        glBindBuffer(GL_COPY_WRITE_BUFFER, buf);
        if (a + n > kUpSize)
        {
            glBufferData(GL_COPY_WRITE_BUFFER, kUpSize, nullptr, GL_STREAM_DRAW);     // orphan
            a = 0;
        }
        if (n > kUpSize) return ~0u;
        glBufferSubData(GL_COPY_WRITE_BUFFER, a, n, data);
        off = a + n;
        return a;
    }

    void draw(uint32_t op, const uint32_t* w, uint32_t bytes)
    {
        if (!vs || !ps) { ++skipped_ff; return; }
        bool alpha_test = rs[RS_ALPHATESTENABLE] && rs[RS_ALPHAFUNC] != 8;
        Program* pr = program(vs, ps, alpha_test);
        if (!pr->ok) { if (pr->pending) ++skipped_pending; else ++skipped_prog; return; }
        uint32_t tw, th;
        if (!bind_targets(&tw, &th)) { ++skipped_other; return; }
        const std::vector<Elem>* el = elements();
        if (!el) { ++skipped_other; return; }

        uint32_t prim = w[0], count = 0, start = 0, base = 0, rmin = 0, rmax = 0;   // rmin/rmax: index range (D3D MinIndex/NumVertices)
        bool indexed = false, up = false, up_idx32 = false;
        uint32_t up_vofs = 0, up_iofs = 0, up_stride = 0;
        const uint8_t* data = (const uint8_t*)w;
        if (op == OP_DRAW) { start = w[1]; count = prim_count_to_vertices(prim, w[2]); }
        else if (op == OP_DRAW_INDEXED)
        {
            base = w[1]; start = w[4]; count = prim_count_to_vertices(prim, w[5]); indexed = true;
            rmin = w[2]; rmax = w[3] ? w[2] + w[3] - 1 : 0;
        }
        else if (op == OP_DRAW_UP)
        {
            count = prim_count_to_vertices(prim, w[1]); up_stride = w[2];
            uint32_t vb = w[3];
            if (16 + vb > bytes) return;
            up_vofs = up_put(up_vb, up_vb_off, data + 16, vb);
            up = true;
        }
        else
        {
            count = prim_count_to_vertices(prim, w[3]); up_idx32 = w[4] != 0; up_stride = w[5];
            rmin = w[1]; rmax = w[2] ? w[1] + w[2] - 1 : 0;
            uint32_t ib = w[6], vb = w[7], vstart = 32 + ((ib + 3) & ~3u);
            if (vstart + vb > bytes) return;
            up_iofs = up_put(up_ib, up_ib_off, data + 32, ib);
            up_vofs = up_put(up_vb, up_vb_off, data + vstart, vb);
            up = indexed = true;
        }
        if (!count || up_vofs == ~0u || up_iofs == ~0u) return;

        if (cur_prog != pr->prog) { glUseProgram(pr->prog); cur_prog = pr->prog; }
        upload_constants(pr);
        float aref = (rs[RS_ALPHAREF] & 255) / 255.f;
        int afunc = rs[RS_ALPHATESTENABLE] ? (int)rs[RS_ALPHAFUNC] : 8;
        if (pr->afunc >= 0 && pr->afunc_val != afunc) { glUniform1i(pr->afunc, afunc); pr->afunc_val = afunc; }
        if (pr->aref >= 0 && pr->aref_val != aref) { glUniform1f(pr->aref, aref); pr->aref_val = aref; }

        // textures
        for (int pass = 0; pass < 2; ++pass)
        {
            const D3dShaderInfo& info = pass ? pr->ps->info : pr->vs->info;
            for (auto& s : info.samplers)
            {
                int stage = pass ? s.reg : 16 + s.reg, unit = pass ? s.reg : 16 + s.reg;
                if (unit >= max_units || stage >= 20) continue;
                GLenum want = s.type == 3 ? GL_TEXTURE_CUBE_MAP : s.type == 4 ? GL_TEXTURE_3D : GL_TEXTURE_2D;
                GLuint g = want == GL_TEXTURE_CUBE_MAP ? dummycube : want == GL_TEXTURE_3D ? dummy3d : dummy2d;
                bool depth = false;
                auto it = tex.find(stage_tex[stage]);
                if (it != tex.end() && it->second->gl && it->second->target == want)
                {
                    bool bound = false;
                    for (auto& r : rt) bound |= r.id == it->first;
                    bound |= ds == it->first;
                    if (!bound) { g = it->second->gl; depth = it->second->f.depth; }
                }
                if (!(gfx_exp & 2) || !unit_tex[unit]) bind_unit(unit, want, g);
                GLuint smp = sampler_for(stage, depth);
                if (unit_smp[unit] != smp) { glBindSampler(unit, smp); unit_smp[unit] = smp; }
            }
        }

        apply_states(tw, th);

        // vertex attributes
        int used = 0, bgra = 0;
        bool instanced = (streams[0].freq & 0x40000000u) != 0;
        uint32_t instances = instanced ? (streams[0].freq & 0xffff ? streams[0].freq & 0xffff : 1) : 1;
        for (auto& in : pr->vs->info.inputs)
        {
            const Elem* e = nullptr;
            for (auto& x : *el) if (x.usage == (uint32_t)in.usage && x.index == (uint32_t)in.index) { e = &x; break; }
            if (!e || in.reg >= 16)
            {
                if (in.reg < 16) glVertexAttrib4f(in.reg, 0, 0, 0, 1);
                continue;
            }
            GLint size; GLenum type; GLboolean norm; uint32_t eb; bool isbgra;
            decl_type(e->type, &size, &type, &norm, &eb, &isbgra);
            GLuint buf;
            uint32_t offset, stride;
            if (up && e->stream == 0) { buf = up_vb; offset = up_vofs + e->offset; stride = up_stride; }
            else
            {
                const Stream& st = streams[e->stream & 15];
                auto b = bufs.find(st.id);
                if (b == bufs.end()) { ++skipped_other; return; }
                buf = b->second->gl;
                stride = st.stride;
                offset = b->second->base + st.offset + e->offset + (indexed && !up ? base * stride : 0);
            }
            uint32_t div = instanced && (streams[e->stream & 15].freq & 0x80000000u) ? 1 : 0;
            Attr& ac = attr[in.reg];
            if (attr_cache && ac.valid && ac.buf == buf && ac.size == size && ac.type == type && ac.norm == norm &&
                ac.stride == stride && ac.offset == offset && ac.div == div)
                ++st_attr_skip;
            else
            {
                glBindBuffer(GL_ARRAY_BUFFER, buf);
                glVertexAttribPointer(in.reg, size, type, norm, stride, (const void*)(uintptr_t)offset);
                if (!ac.valid || ac.div != div) glVertexAttribDivisor(in.reg, div);
                ac = Attr{buf, size, type, norm, stride, offset, div, true};
                ++st_attr_set;
            }
            used |= 1 << in.reg;
            if (isbgra) bgra |= 1 << in.reg;
        }
        for (int a = 0; a < 16; ++a)
        {
            bool want = (used >> a) & 1, have = (enabled_attribs >> a) & 1;
            if (want && !have) glEnableVertexAttribArray(a);
            if (!want && have) glDisableVertexAttribArray(a);
        }
        enabled_attribs = used;
        if (pr->bgra >= 0 && pr->bgra_val != bgra) { glUniform1i(pr->bgra, bgra); pr->bgra_val = bgra; }

        GLenum mode = prim_mode(prim);
        if (debug_mode & 64) { ++draws; return; }       // FNV_GFX_DEBUG 64: everything but the draw call itself
        if (debug_mode & 32) glEnable(GL_RASTERIZER_DISCARD);   // 32: vertex work only
        // 2048: every draw of frame FNV_GFX_DEBUG_FRAME in an occlusion query; present() reports the draws (and their
        // indices) that produced no visible sample: what occlusion culling could save, at least (draw order, not the
        // final depth)
        GLuint oq = 0;
        if ((debug_mode & 2048) && frames == dbg_frame) { glGenQueries(1, &oq); glBeginQuery(GL_ANY_SAMPLES_PASSED, oq); }
        if (op == OP_DRAW_INDEXED_UP)
        {
            if (cur_ebo != up_ib || !attr_cache) { glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, up_ib); cur_ebo = up_ib; }
            if (rmax >= rmin && rmax && use_range)
                glDrawRangeElements(mode, rmin, rmax, count, up_idx32 ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT, (const void*)(uintptr_t)up_iofs);
            else glDrawElements(mode, count, up_idx32 ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT, (const void*)(uintptr_t)up_iofs);
        }
        else if (indexed)
        {
            auto ib = bufs.find(indices);
            if (ib == bufs.end()) { if (oq) { glEndQuery(GL_ANY_SAMPLES_PASSED); glDeleteQueries(1, &oq); } ++skipped_other; return; }
            if (cur_ebo != ib->second->gl || !attr_cache) { glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ib->second->gl); cur_ebo = ib->second->gl; }
            uint32_t isz = ib->second->kind == 2 ? 4 : 2;
            GLenum it = isz == 4 ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT;
            const uintptr_t io = ib->second->base + start * isz;
            if (instances > 1) glDrawElementsInstanced(mode, count, it, (const void*)io, instances);
            else if (rmax >= rmin && rmax && use_range) glDrawRangeElements(mode, rmin, rmax, count, it, (const void*)io);
            else glDrawElements(mode, count, it, (const void*)io);
        }
        else if (instances > 1) glDrawArraysInstanced(mode, start, count, instances);
        else glDrawArrays(mode, start, count);
        if (oq) { glEndQuery(GL_ANY_SAMPLES_PASSED); occ_q.push_back({oq, count * (instances ? instances : 1), rt[0].id, rs[RS_ALPHABLENDENABLE] != 0}); }
        ++draws;
        if (g_pal_occlusion && ds) ++ds_draws[ds];
        dbg_last_count = count; dbg_last_instances = instances;
        static const bool finish = getenv("FNV_GFX_FINISH") != nullptr;   // diagnosis: each draw's own GPU time
        if (finish) glFinish();
        if (debug_mode && frames == dbg_frame) { auto& c = dbg_targets[rt[0].id]; c.first++; c.second = tw * 10000 + th; dbg_prims[rt[0].id] += count; }
        if ((debug_mode & 1) && frames == dbg_frame && (rt[0].id == 1 || draws <= 3))
            glog("[gfx] draw %u: op %u prim %u count %u rt %u/%u ds %u target %ux%u vp %d,%d %dx%d z %.2f-%.2f cmask %u blend %u vs %u ps %u\n",
                 draws, op, prim, count, rt[0].id, rt[1].id, ds, tw, th, viewport[0], viewport[1], viewport[2], viewport[3],
                 zmin, zmax, rs[RS_COLORWRITEENABLE], rs[RS_ALPHABLENDENABLE], vs, ps);
    }

    // re-send the registers [first, last] that differ from what the program holds (all of them the first time)
    void send_consts(GLint loc, int n, const float* src, std::vector<float>& shadow, bool seq)
    {
        if (!const_diff || !seq || shadow.size() != (size_t)n * 4)
        {
            glUniform4fv(loc, n, src);
            shadow.assign(src, src + n * 4);
            st_const_regs += n; ++st_const_full;
            return;
        }
        const uint32_t* a = (const uint32_t*)src; const uint32_t* b = (const uint32_t*)shadow.data();
        int first = -1, last = -1;
        for (int r = 0; r < n; ++r)
        {
            const uint32_t* x = a + r * 4; const uint32_t* y = b + r * 4;
            if (x[0] != y[0] || x[1] != y[1] || x[2] != y[2] || x[3] != y[3]) { if (first < 0) first = r; last = r; }
        }
        if (first < 0 || (gfx_exp & 1)) return;
        glUniform4fv(loc + first, last - first + 1, src + first * 4);
        memcpy(shadow.data() + first * 4, src + first * 4, (last - first + 1) * 16);
        st_const_regs += last - first + 1;
    }

    void upload_constants(Program* pr)
    {
        // only the registers each stage declares (highest used + 1); re-sent when the game changed any since
        int vn = pr->vs->info.const_count, pn = pr->ps->info.const_count;
        if (pr->vc >= 0 && vn && pr->vver != vver) { send_consts(pr->vc, vn, vsc, pr->vshadow, pr->vc_seq); pr->vver = vver; }
        if (pr->pc >= 0 && pn && pr->pver != pver) { send_consts(pr->pc, pn, psc, pr->pshadow, pr->pc_seq); pr->pver = pver; }
        if (pr->vci >= 0 && pr->viver != viver) { glUniform4iv(pr->vci, 16, vsi); pr->viver = viver; }
        if (pr->pci >= 0 && pr->piver != piver) { glUniform4iv(pr->pci, 16, psi); pr->piver = piver; }
        if (pr->vcb >= 0 && pr->vbver != vbver) { glUniform1iv(pr->vcb, 16, vsb); pr->vbver = vbver; }
        if (pr->pcb >= 0 && pr->pbver != pbver) { glUniform1iv(pr->pcb, 16, psb); pr->pbver = pbver; }
    }

    // ---- clears, copies -------------------------------------------------------------------------------------------
    void clear(const uint32_t* w)
    {
        uint32_t tw, th;
        if (!bind_targets(&tw, &th)) return;
        uint32_t flags = w[0], color = w[1];
        GLbitfield mask = 0;
        if (flags & 1)
        {
            mask |= GL_COLOR_BUFFER_BIT;
            glClearColor(((color >> 16) & 255) / 255.f, ((color >> 8) & 255) / 255.f, (color & 255) / 255.f, (color >> 24) / 255.f);
            if (gs.cmask != 15) { glColorMask(1, 1, 1, 1); gs.cmask = 15; }
        }
        if ((flags & 2) && ds)
        {
            mask |= GL_DEPTH_BUFFER_BIT;
            glClearDepthf(fl(w[2]));
            if (gs.depth_write != 1) { glDepthMask(GL_TRUE); gs.depth_write = 1; }
        }
        if ((flags & 4) && ds)
        {
            mask |= GL_STENCIL_BUFFER_BIT;
            glClearStencil((GLint)(w[3] & 255));
            glStencilMask(0xff);
            gs.st_valid = false;
        }
        if (!mask) return;
        // D3D clears the viewport rectangle (and the scissor rectangle when scissoring is on)
        int32_t x = viewport[0], y = viewport[1], cw = viewport[2], ch = viewport[3];
        if (rs[RS_SCISSORTESTENABLE])
        {
            int32_t x1 = x + cw, y1 = y + ch;
            if (scissor[0] > x) x = scissor[0];
            if (scissor[1] > y) y = scissor[1];
            if (scissor[2] < x1) x1 = scissor[2];
            if (scissor[3] < y1) y1 = scissor[3];
            cw = x1 > x ? x1 - x : 0; ch = y1 > y ? y1 - y : 0;
        }
        set_enable(GL_SCISSOR_TEST, 1, gs.scissor);
        int32_t r[4] = {x, y, cw, ch};
        if (memcmp(r, gs.sc, sizeof r)) { glScissor(x, y, cw, ch); memcpy(gs.sc, r, sizeof r); }
        glClear(mask);
    }

    void attach(GLenum fb_target, Tex* t, uint32_t face, uint32_t level)
    {
        GLenum tgt = t->kind == 1 ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + face : GL_TEXTURE_2D;
        GLenum att = t->f.depth ? GL_DEPTH_STENCIL_ATTACHMENT : GL_COLOR_ATTACHMENT0;
        glFramebufferTexture2D(fb_target, att, tgt, t->gl, level);
    }

    void stretch(const uint32_t* w)
    {
        if (debug_mode && frames == dbg_frame) glog("[gfx] stretch %u -> %u (filter %u)\n", w[0], w[7], w[14]);
        auto s = tex.find(w[0]), d = tex.find(w[7]);
        if (s == tex.end() || d == tex.end() || !s->second->gl || !d->second->gl) return;
        Tex* st = s->second.get(); Tex* dt = d->second.get();
        if (st->f.depth != dt->f.depth) return;
        uint32_t sl = w[2], dl = w[9];
        int32_t sw = (int32_t)(st->gw >> sl ? st->gw >> sl : 1), sh = (int32_t)(st->gh >> sl ? st->gh >> sl : 1);
        int32_t dw = (int32_t)(dt->gw >> dl ? dt->gw >> dl : 1), dh = (int32_t)(dt->gh >> dl ? dt->gh >> dl : 1);
        int32_t sr[4] = {0, 0, sw, sh}, dr[4] = {0, 0, dw, dh};
        if ((int32_t)w[5] != -1 && w[5]) { sr[0] = w[3]; sr[1] = w[4]; sr[2] = w[5]; sr[3] = w[6]; }
        if ((int32_t)w[12] != -1 && w[12]) { dr[0] = w[10]; dr[1] = w[11]; dr[2] = w[12]; dr[3] = w[13]; }
        glBindFramebuffer(GL_READ_FRAMEBUFFER, read_fbo);
        attach(GL_READ_FRAMEBUFFER, st, w[1], sl);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, draw_fbo);
        attach(GL_DRAW_FRAMEBUFFER, dt, w[8], dl);
        set_enable(GL_SCISSOR_TEST, 0, gs.scissor);
        bool depth = st->f.depth;
        glBlitFramebuffer(sr[0], sr[1], sr[2], sr[3], dr[0], dr[1], dr[2], dr[3], depth ? GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT : GL_COLOR_BUFFER_BIT,
                          depth || w[14] == 1 ? GL_NEAREST : GL_LINEAR);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        cur_fbo = ~0u;
    }

    void color_fill(const uint32_t* w)
    {
        auto it = tex.find(w[0]);
        if (it == tex.end() || !it->second->gl || it->second->f.depth) return;
        Tex* t = it->second.get();
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, draw_fbo);
        attach(GL_DRAW_FRAMEBUFFER, t, w[1], w[2]);
        int32_t l = (int32_t)w[3], tp = (int32_t)w[4], r = (int32_t)w[5], b = (int32_t)w[6];
        if (l == -1 && r == -1) { l = 0; tp = 0; r = (int32_t)t->gw; b = (int32_t)t->gh; }
        set_enable(GL_SCISSOR_TEST, 1, gs.scissor);
        glScissor(l, tp, r - l, b - tp);
        gs.sc[0] = -1;
        if (gs.cmask != 15) { glColorMask(1, 1, 1, 1); gs.cmask = 15; }
        uint32_t c = w[7];
        glClearColor(((c >> 16) & 255) / 255.f, ((c >> 8) & 255) / 255.f, (c & 255) / 255.f, (c >> 24) / 255.f);
        glClear(GL_COLOR_BUFFER_BIT);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        cur_fbo = ~0u;
    }

    void resize(uint32_t w, uint32_t h)
    {
        auto it = tex.find(1);
        if (it != tex.end() && it->second->w == w && it->second->h == h) return;
        uint32_t c[8] = {1, 3, 22, w, h, 1, 1, 1};
        create_texture(c);
        viewport[0] = 0; viewport[1] = 0; viewport[2] = (int32_t)w; viewport[3] = (int32_t)h;
        glog("[gfx] back buffer %ux%u\n", w, h);
    }

    struct OccQ { GLuint q; uint32_t count, target; bool blend; };
    std::vector<OccQ> occ_q;
    void report_occlusion()
    {
        struct T { uint32_t draws = 0, hidden = 0, hidden_blend = 0; uint64_t idx = 0, hidden_idx = 0; };
        std::map<uint32_t, T> per;
        for (auto& o : occ_q)
        {
            GLuint any = 1;
            glGetQueryObjectuiv(o.q, GL_QUERY_RESULT, &any);
            glDeleteQueries(1, &o.q);
            T& t = per[o.target];
            ++t.draws; t.idx += o.count;
            if (!any) { ++t.hidden; t.hidden_idx += o.count; t.hidden_blend += o.blend; }
        }
        for (auto& kv : per)
            glog("[gfx] occlusion frame %u target %u: %u draws, %u produced no visible sample (%u blended); indices %llu, hidden %llu (%.0f%%)\n",
                 frames, kv.first, kv.second.draws, kv.second.hidden, kv.second.hidden_blend, (unsigned long long)kv.second.idx,
                 (unsigned long long)kv.second.hidden_idx, kv.second.idx ? 100.0 * kv.second.hidden_idx / kv.second.idx : 0.0);
        occ_q.clear();
    }
    void present()
    {
        if (!occ_q.empty()) report_occlusion();
        if (g_pal_occlusion) { occ_capture(); occ_collect(); ds_draws.clear(); }
        collect_programs();
        auto it = tex.find(1);
        if (it != tex.end() && it->second->gl)
        {
            Tex* bb = it->second.get();
            glBindFramebuffer(GL_READ_FRAMEBUFFER, read_fbo);
            glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, bb->gl, 0);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
            set_enable(GL_SCISSOR_TEST, 0, gs.scissor);
            if (gs.cmask != 15) { glColorMask(1, 1, 1, 1); gs.cmask = 15; }
            // keep the aspect ratio: letterbox into the window
            int32_t ww = win_w, wh = win_h, dw = ww, dh = (int32_t)((int64_t)ww * bb->gh / bb->gw);
            if (dh > wh) { dh = wh; dw = (int32_t)((int64_t)wh * bb->gw / bb->gh); }
            int32_t x0 = (ww - dw) / 2, y0 = (wh - dh) / 2;
            glClearColor(0, 0, 0, 1);
            glClear(GL_COLOR_BUFFER_BIT);
            glBlitFramebuffer(0, 0, bb->gw, bb->gh, x0, y0 + dh, x0 + dw, y0, GL_COLOR_BUFFER_BIT, GL_LINEAR);
            draw_overlay();
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            cur_fbo = ~0u;
        }
        if (debug_mode && frames == dbg_frame)
            for (auto& kv : dbg_targets) glog("[gfx] frame 1000 target %u (%ux%u, fmt %u): %d draws\n", kv.first, kv.second.second / 10000,
                                              kv.second.second % 10000, tex.count(kv.first) ? tex[kv.first]->fmt : 0, kv.second.first),
                glog("[gfx]   ... %llu vertices/indices\n", (unsigned long long)dbg_prims[kv.first]);
        frame_fence();
        ++frames;
        snap();
        if (frames % 300 == 1)
            glog("[gfx] frame %u: %u draws, skipped %u fixed-function, %u no program, %u other; %zu textures, %zu programs; "
                 "texture levels from packs %u, encoded here %u (%.0f ms); programs from cache %u, compiled %u (%.0f ms)\n",
                 frames, draws, skipped_ff, skipped_prog, skipped_other, tex.size(), programs.size(), pack_hits, pack_misses, encode_ms,
                 cache_hits, cache_misses, compile_ms);
        if (frames % 300 == 1) log_gpu_memory();
        if (frames % 300 == 1 && frames > 1)
        {
            glog("[gfx] per frame: attributes set %.0f, reused %.0f; constant registers sent %.0f (%.0f full uploads)\n",
                 st_attr_set / 300.0, st_attr_skip / 300.0, st_const_regs / 300.0, st_const_full / 300.0);
            st_attr_set = st_attr_skip = st_const_regs = st_const_full = 0;
        }
        if (frames % 300 == 1 && skipped_pending_total) glog("[gfx] draws skipped waiting for programs so far: %u\n", skipped_pending_total);
        skipped_pending_total += skipped_pending; skipped_pending = 0;
        draws = skipped_ff = skipped_prog = skipped_other = 0;
    }

    // ---- GPU memory estimate (every 300 frames): GL storage of textures (compressed ETC2 RGB 0.5, RGBA 1 byte a pixel),
    // render targets and buffers; the driver's own total is /sys/kernel/debug/mali0/gpu_memory (pages)
    void log_gpu_memory()
    {
        double texb = 0, rtb = 0, bufb = 0, texc = 0;
        uint32_t ntex = 0, nrt = 0, nbuf = 0, nbig = 0;
        for (auto& kv : tex)
        {
            const Tex& t = *kv.second;
            if (!t.gl) continue;
            double bpp = t.cfmt == 0x9274 ? 0.5 : t.cfmt ? 1.0 : 4.0;
            if (!t.cfmt)
                switch (t.f.ifmt)
                {
                case GL_RGBA16F: bpp = 8; break;
                case GL_R8: bpp = 1; break;
                case GL_RG8: case GL_RGB565: bpp = 2; break;
                default: break;
                }
            double px = 0;
            uint32_t w = t.gw, h = t.gh;
            for (uint32_t l = 0; l < t.glevels; ++l, w = w > 1 ? w / 2 : 1, h = h > 1 ? h / 2 : 1)
                px += t.cfmt ? (double)((w + 3) & ~3u) * ((h + 3) & ~3u) : (double)w * h;
            double b = px * bpp * (t.target == GL_TEXTURE_CUBE_MAP ? 6 : t.target == GL_TEXTURE_3D ? t.depth : 1);
            if (t.render) { rtb += b; ++nrt; } else { texb += b; ++ntex; if (t.cfmt) texc += b; }
        }
        uint32_t nsub = 0, nown = 0;
        for (auto& kv : bufs) { bufb += kv.second->size; ++nbuf; nbig += kv.second->size >= 65536; (kv.second->arena >= 0 ? nsub : nown)++; }
        glog("[gfx] memory: textures %.0f MB (%.0f compressed, %u), render targets %.0f MB (%u), buffers %.0f MB (%u, %u >= 64 KB)\n",
             texb / 1048576, texc / 1048576, ntex, rtb / 1048576, nrt, bufb / 1048576, nbuf, nbig);
        if (!arenas.empty())
        {
            double live = 0, holes = 0;
            for (auto& a : arenas) { live += a.live; for (auto& h : a.holes) holes += h.second.first; }
            glog("[gfx] buffers: %u in %zu arenas (%.0f MB used, %.0f MB free in holes), %u own GL buffers, %u moved out\n",
                 nsub, arenas.size(), live / 1048576, holes / 1048576, nown, st_sub_moved);
        }
    }

    // ---- text overlay (the fps counter): a 5x7 font rasterised into a small texture when the text changes, blitted
    // to the top centre of the window after the back buffer (read FBO bound by present)
    std::string ov_text, ov_drawn;
    GLuint ov_tex = 0;
    int ov_w = 0, ov_h = 0;
    static const uint8_t* glyph(char c)
    {
        static const uint8_t digits[10][7] = {
            {14, 17, 19, 21, 25, 17, 14}, {4, 12, 4, 4, 4, 4, 14}, {14, 17, 1, 2, 4, 8, 31}, {31, 2, 4, 2, 1, 17, 14},
            {2, 6, 10, 18, 31, 2, 2}, {31, 16, 30, 1, 1, 17, 14}, {6, 8, 16, 30, 17, 17, 14}, {31, 1, 2, 4, 8, 8, 8},
            {14, 17, 17, 14, 17, 17, 14}, {14, 17, 17, 15, 1, 2, 12}};
        static const uint8_t dot[7] = {0, 0, 0, 0, 0, 12, 12}, F[7] = {31, 16, 16, 30, 16, 16, 16},
                             P[7] = {30, 17, 17, 30, 16, 16, 16}, S[7] = {15, 16, 16, 14, 1, 1, 30},
                             C[7] = {14, 17, 16, 16, 16, 17, 14}, U[7] = {17, 17, 17, 17, 17, 17, 14},
                             G[7] = {14, 17, 16, 23, 17, 17, 15}, pct[7] = {24, 25, 2, 4, 8, 19, 3}, space[7] = {};
        if (c >= '0' && c <= '9') return digits[c - '0'];
        switch (c) { case '.': return dot; case 'F': return F; case 'P': return P; case 'S': return S;
                     case 'C': return C; case 'U': return U; case 'G': return G; case '%': return pct; default: return space; }
    }
    void draw_overlay()
    {
        if (ov_text.empty()) return;
        int scale = win_h >= 400 ? 2 : 1;
        if (ov_text != ov_drawn)
        {
            ov_drawn = ov_text;
            int n = (int)ov_text.size();
            ov_w = (n * 6 + 3) * scale; ov_h = 11 * scale;
            std::vector<uint32_t> px((size_t)ov_w * ov_h, 0xff000000u);      // opaque black box, white text
            for (int i = 0; i < n; ++i)
            {
                const uint8_t* g = glyph(ov_text[i]);
                for (int y = 0; y < 7; ++y)
                    for (int x = 0; x < 5; ++x)
                        if (g[y] >> (4 - x) & 1)
                            for (int sy = 0; sy < scale; ++sy)
                                for (int sx = 0; sx < scale; ++sx)
                                    px[(size_t)((2 + y) * scale + sy) * ov_w + (2 + i * 6 + x) * scale + sx] = 0xffffffffu;
            }
            if (!ov_tex) glGenTextures(1, &ov_tex);
            active_unit(0);
            glBindTexture(GL_TEXTURE_2D, ov_tex);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, ov_w, ov_h, 0, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glBindTexture(GL_TEXTURE_2D, 0);
            unit_tex[0] = 0;                                               // unit 0's binding changed behind the cache
        }
        glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, ov_tex, 0);
        int x0 = (win_w - ov_w) / 2, top = win_h;                          // GL window origin: bottom left
        glBlitFramebuffer(0, 0, ov_w, ov_h, x0, top, x0 + ov_w, top - ov_h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    }

    // FNV_GFX_SNAP=N: every N frames write the back buffer to /tmp/fnv_bb_<frame>.ppm (debugging, independent of
    // the compositor)
    void snap()
    {
        static int every = getenv("FNV_GFX_SNAP") ? atoi(getenv("FNV_GFX_SNAP")) : 0;
        if (every <= 0 || frames % (uint32_t)every) return;
        auto it = tex.find(1);
        if (it == tex.end() || !it->second->gl) return;
        Tex* bb = it->second.get();
        std::vector<uint8_t> px((size_t)bb->gw * bb->gh * 4);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, read_fbo);
        glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, bb->gl, 0);
        glReadPixels(0, 0, bb->gw, bb->gh, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        cur_fbo = ~0u;
        char name[64];
        snprintf(name, sizeof name, "/tmp/fnv_bb_%05u.ppm", frames);
        if (FILE* f = fopen(name, "wb"))
        {
            fprintf(f, "P6\n%u %u\n255\n", bb->gw, bb->gh);
            for (size_t i = 0; i < (size_t)bb->gw * bb->gh; ++i) fwrite(&px[i * 4], 1, 3, f);   // rows top-down already
            fclose(f);
        }
    }

    // ---- dispatch -------------------------------------------------------------------------------------------------
    // FNV_GFX_DEBUG 512: every operation of frame FNV_GFX_DEBUG_FRAME (target switches, clears, copies, draws with
    // their target and textures), rendering unchanged
    void trace_op(uint32_t op, const uint32_t* w, uint32_t bytes)
    {
        auto desc = [this](uint32_t id) {
            auto t = tex.find(id);
            char b[64];
            if (t == tex.end()) snprintf(b, sizeof b, "%u(?)", id);
            else snprintf(b, sizeof b, "%u(%ux%u f%u%s)", id, t->second->w, t->second->h, t->second->fmt, t->second->render ? " rt" : "");
            return std::string(b);
        };
        switch (op)
        {
        case OP_SET_TARGET: glog("[trace] target %u = %s face %u level %u\n", w[0], desc(w[1]).c_str(), w[2], w[3]); break;
        case OP_SET_DEPTH: glog("[trace] depth = %s\n", desc(w[0]).c_str()); break;
        case OP_CLEAR: glog("[trace] clear flags %#x color %08x (target %s)\n", w[0], w[1], desc(rt[0].id).c_str()); break;
        case OP_STRETCH: glog("[trace] stretch %s [%d,%d,%d,%d] -> %s [%d,%d,%d,%d] filter %u\n", desc(w[0]).c_str(), (int)w[3], (int)w[4], (int)w[5], (int)w[6],
                              desc(w[7]).c_str(), (int)w[10], (int)w[11], (int)w[12], (int)w[13], w[14]); break;
        case OP_COLOR_FILL: glog("[trace] colorfill %s\n", desc(w[0]).c_str()); break;
        case OP_VIEWPORT: glog("[trace] viewport %d %d %d %d\n", (int)w[0], (int)w[1], (int)w[2], (int)w[3]); break;
        case OP_CREATE_TEXTURE: glog("[trace] create texture %u kind %u fmt %u %ux%u levels %u usage %#x\n", w[0], w[1], w[2], w[3], w[4], w[6], w[7]); break;
        case OP_DRAW: case OP_DRAW_INDEXED: case OP_DRAW_UP: case OP_DRAW_INDEXED_UP:
        {
            std::string t;
            for (int st = 0; st < 20; ++st) if (stage_tex[st]) t += " s" + std::to_string(st) + "=" + desc(stage_tex[st]);
            auto psh = shaders.find(ps);
            if (psh != shaders.end()) { t += " | ps samples"; for (auto& sm : psh->second->info.samplers) t += " s" + std::to_string(sm.reg); }
            glog("[trace] draw op %u vs %u ps %u -> %s blend %u%s\n", op, vs, ps, desc(rt[0].id).c_str(), rs[RS_ALPHABLENDENABLE], t.c_str());
            break;
        }
        default: break;
        }
    }

    // per-frame timing of the renderer's work (FNV_GFX_SLOW=<ms>, default 50: frames whose packets took longer are
    // logged with the split): texture uploads (of which pack reads), draws, the rest
    uint32_t dbg_last_count = 0, dbg_last_instances = 0;
    // glDrawRangeElements with D3D's MinIndex/NumVertices (FNV_GFX_RANGE=0: plain glDrawElements). Indices are relative
    // to the base vertex here (applied through the attribute offsets), as D3D's MinIndex is.
    const bool use_range = !(getenv("FNV_GFX_RANGE") && !atoi(getenv("FNV_GFX_RANGE")));
    // FNV_GFX_DEBUG reports: frame N (default 1000); the 512 trace also takes a range "a-b"
    const uint32_t dbg_frame = getenv("FNV_GFX_DEBUG_FRAME") ? (uint32_t)atoi(getenv("FNV_GFX_DEBUG_FRAME")) : 1000;
    const uint32_t dbg_last = [] { const char* e = getenv("FNV_GFX_DEBUG_FRAME"); const char* d = e ? strchr(e, '-') : nullptr;
                                   return d ? (uint32_t)atoi(d + 1) : 0u; }();
    double fr_upload_ms = 0, fr_read_ms = 0, fr_draw_ms = 0, fr_other_ms = 0, fr_start = 0;
    uint64_t fr_read_bytes = 0;
    uint32_t fr_uploads = 0;
    void packet(uint32_t op, const uint32_t* w, uint32_t bytes)
    {
        bool tracing = (debug_mode & 512) && (frames == dbg_frame || (dbg_last && frames >= dbg_frame && frames <= dbg_last));
        if (tracing && op == OP_PRESENT) glog("[trace] ---- present (frame %u)\n", frames);
        if (tracing) trace_op(op, w, bytes);
        if (tracing && (debug_mode & 1024)) glFinish();          // 1024: each operation's own GPU time in the trace
        double t0 = gfx_now_ms();
        packet_(op, w, bytes);
        if (tracing && (debug_mode & 1024))
        {
            glFinish();
            double g = gfx_now_ms() - t0;
            if (g >= 0.3) glog("[trace]   ^ %.2f ms\n", g);
        }
        double dt = gfx_now_ms() - t0;
        if (op == OP_UPLOAD_TEXTURE) { fr_upload_ms += dt; ++fr_uploads; }
        else if (op == OP_DRAW || op == OP_DRAW_INDEXED || op == OP_DRAW_UP || op == OP_DRAW_INDEXED_UP)
        {
            fr_draw_ms += dt;
            if (dt > 100)
            {
                auto t = tex.find(rt[0].id);
                glog("[gfx] slow draw %.0f ms: op %u, vs %u ps %u (%zu programs), prim %u, %u vertices x %u instances, target %u (%ux%u fmt %u)\n", dt, op,
                     vs, ps, programs.size(), w[0], dbg_last_count, dbg_last_instances, rt[0].id, t != tex.end() ? t->second->gw : 0,
                     t != tex.end() ? t->second->gh : 0, t != tex.end() ? t->second->fmt : 0);
                if (const std::vector<Elem>* els = elements())
                    for (const Elem& e : *els)
                    {
                        const Stream& sm = streams[e.stream & 15];
                        std::string bytes_s;
                        auto bi = bufs.find(sm.id);
                        if (bi != bufs.end() && sm.offset + e.offset + 16 <= bi->second->size)
                        {
                            glBindBuffer(GL_ARRAY_BUFFER, bi->second->gl);
                            if (const uint8_t* m = (const uint8_t*)glMapBufferRange(GL_ARRAY_BUFFER, bi->second->base + sm.offset + e.offset, 16, GL_MAP_READ_BIT))
                            {
                                char hb[4];
                                for (int k = 0; k < 16; ++k) { snprintf(hb, sizeof hb, "%02x", m[k]); bytes_s += hb; }
                                float f[4]; memcpy(f, m, 16);
                                char fb[96]; snprintf(fb, sizeof fb, " (as floats %g %g %g %g)", f[0], f[1], f[2], f[3]); bytes_s += fb;
                                glUnmapBuffer(GL_ARRAY_BUFFER);
                            }
                        }
                        glog("[gfx]   element usage %u index %u type %u stream %u offset %u (stride %u, stream offset %u, freq %#x): %s\n",
                             e.usage, e.index, e.type, e.stream, e.offset, sm.stride, sm.offset, sm.freq, bytes_s.c_str());
                    }
                for (int st = 0; st < 20; ++st)
                {
                    auto ti = tex.find(stage_tex[st]);
                    if (!stage_tex[st] || ti == tex.end()) continue;
                    Tex* x = ti->second.get();
                    glog("[gfx]   stage %d: texture %u %ux%u (GL %ux%u, %u levels) fmt %u cfmt %#x%s%s, uploaded %d frames ago\n", st,
                         x->id, x->w, x->h, x->gw, x->gh, x->glevels, x->fmt, x->cfmt, x->render ? " render target" : "",
                         x->deferred ? " deferred" : "", x->uploaded_frame ? (int)(frames - x->uploaded_frame) : -1);
                }
                auto a = shaders.find(vs), b = shaders.find(ps);
                char name[64];
                snprintf(name, sizeof name, "/tmp/slow_%u_%u.glsl", vs, ps);
                if (a != shaders.end() && b != shaders.end())
                    if (FILE* f = fopen(name, "w"))
                    {
                        fprintf(f, "%s\n//----- fragment\n%s\n//----- vci/pci/pcb\n", a->second->info.glsl.c_str(), b->second->info.glsl.c_str());
                        for (int i = 0; i < 16; ++i) fprintf(f, "// pci[%d] = %d %d %d %d\n", i, (int)psi[i * 4], (int)psi[i * 4 + 1], (int)psi[i * 4 + 2], (int)psi[i * 4 + 3]);
                        fclose(f);
                    }
            }
        }
        else fr_other_ms += dt;
        if (op == OP_PRESENT)
        {
            static const double slow = getenv("FNV_GFX_SLOW") ? atof(getenv("FNV_GFX_SLOW")) : 50;
            double total = fr_upload_ms + fr_draw_ms + fr_other_ms;
            if (total > slow)
                glog("[gfx] slow frame %u: %.0f ms in packets = uploads %.0f (%u levels; pack reads %.0f ms, %.1f MB) + draws %.0f + other %.0f\n",
                     frames, total, fr_upload_ms, fr_uploads, fr_read_ms, fr_read_bytes / 1048576.0, fr_draw_ms, fr_other_ms);
            fr_upload_ms = fr_read_ms = fr_draw_ms = fr_other_ms = 0; fr_read_bytes = 0; fr_uploads = 0;
        }
        if (debug_mode & 1)
        {
            static int logged;
            GLenum e = glGetError();
            if (e && logged < 40) { ++logged; glog("[gfx] GL error %04x after packet %u (frame %u)\n", e, op, frames); }
        }
    }
    void packet_(uint32_t op, const uint32_t* w, uint32_t bytes)
    {
        switch (op)
        {
        case OP_CREATE_TEXTURE: create_texture(w); break;
        case OP_DESTROY: destroy(w[0]); break;
        case OP_UPLOAD_TEXTURE: upload_texture(w, bytes); break;
        case OP_CREATE_BUFFER: create_buffer(w, bytes); break;
        case OP_UPLOAD_BUFFER: upload_buffer(w, bytes); break;
        case OP_CREATE_SHADER: create_shader(w, bytes); break;
        case OP_CREATE_DECL:
        {
            std::vector<Elem> el;
            const uint8_t* e = (const uint8_t*)(w + 2);
            for (uint32_t i = 0; i < w[1] && 8 + (i + 1) * 8 <= bytes; ++i, e += 8)
            {
                uint32_t stream = e[0] | (e[1] << 8);
                if (stream == 0xff || e[4] == 17) { if (stream == 0xff) break; continue; }
                el.push_back({stream, (uint32_t)(e[2] | (e[3] << 8)), e[4], e[6], e[7]});
            }
            decls[w[0]] = el;
            break;
        }
        case OP_RENDER_STATE: if (w[0] < 256) rs[w[0]] = w[1]; break;
        case OP_SAMPLER_STATE: if (w[0] < 20 && w[1] < 14) ss[w[0]][w[1]] = w[2]; break;
        case OP_SET_TEXTURE: if (w[0] < 20) stage_tex[w[0]] = w[1]; break;
        case OP_SET_SHADER: if (w[0]) ps = w[1]; else vs = w[1]; break;
        case OP_SHADER_CONST:
        {
            uint32_t stage = w[0], start = w[1], n = w[2], max = stage ? 224 : 256;
            if (start >= max) break;
            if (start + n > max) n = max - start;
            if (12 + n * 16 > bytes) break;
            memcpy((stage ? psc : vsc) + start * 4, w + 3, n * 16);
            if (stage) ++pver; else ++vver;
            break;
        }
        case OP_SHADER_CONST_I:
        {
            uint32_t stage = w[0], start = w[1], n = w[2];
            if (start + n > 16 || 12 + n * 16 > bytes) break;
            memcpy((stage ? psi : vsi) + start * 4, w + 3, n * 16);
            if (stage) ++piver; else ++viver;
            break;
        }
        case OP_READ_BUFFER:
        {
            auto it = bufs.find(w[0]);
            if (it != bufs.end() && w[1] < it->second->size)
            {
                uint32_t n = std::min(w[2], it->second->size - w[1]);
                glBindBuffer(GL_COPY_READ_BUFFER, it->second->gl);
                if (const void* src = glMapBufferRange(GL_COPY_READ_BUFFER, it->second->base + w[1], n, GL_MAP_READ_BIT))
                {
                    memcpy((void*)(uintptr_t)w[3], src, n);
                    glUnmapBuffer(GL_COPY_READ_BUFFER);
                }
            }
            g_pal_readback_done.store(w[4], std::memory_order_release);
            break;
        }
        case OP_SHADER_CONST_B:
        {
            uint32_t stage = w[0], start = w[1], n = w[2];
            if (start + n > 16 || 12 + n * 4 > bytes) break;
            memcpy((stage ? psb : vsb) + start, w + 3, n * 4);
            if (stage) ++pbver; else ++vbver;
            break;
        }
        case OP_SET_STREAM: if (w[0] < 16) { streams[w[0]].id = w[1]; streams[w[0]].offset = w[2]; streams[w[0]].stride = w[3]; } break;
        case OP_STREAM_FREQ: if (w[0] < 16) streams[w[0]].freq = w[1]; break;
        case OP_SET_INDICES: indices = w[0]; break;
        case OP_SET_DECL: decl = w[0]; break;
        case OP_SET_FVF: fvf = w[0]; decl = 0; break;
        case OP_SET_TARGET:
            if (w[0] < 4) { rt[w[0]].id = w[1]; rt[w[0]].face = w[2]; rt[w[0]].level = w[3]; }
            break;
        case OP_SET_DEPTH: ds = w[0]; break;
        case OP_VIEWPORT:
            viewport[0] = (int32_t)w[0]; viewport[1] = (int32_t)w[1]; viewport[2] = (int32_t)w[2]; viewport[3] = (int32_t)w[3];
            zmin = fl(w[4]); zmax = fl(w[5]);
            break;
        case OP_SCISSOR: for (int i = 0; i < 4; ++i) scissor[i] = (int32_t)w[i]; break;
        case OP_CLEAR: if (g_pal_occlusion) occ_on_clear(w); clear(w); break;
        case OP_DRAW: case OP_DRAW_INDEXED: case OP_DRAW_UP: case OP_DRAW_INDEXED_UP: draw(op, w, bytes); break;
        case OP_STRETCH: stretch(w); break;
        case OP_COLOR_FILL: color_fill(w); break;
        case OP_RESIZE: resize(w[0], w[1]); break;
        case OP_PRESENT: case OP_TEX_STAGE_STATE: case OP_SET_TRANSFORM: break;
        default: warn("unknown packet " + std::to_string(op)); break;
        }
    }
};

Gles* gles_create(int w, int h)
{
    Gles* g = new Gles();
    g->win_w = w;
    g->win_h = h;
    g->init();
    return g;
}
void gles_packet(Gles* g, uint32_t op, const uint32_t* p, uint32_t bytes) { g->packet(op, p, bytes); }
void gles_present(Gles* g) { g->present(); }
void gles_overlay(Gles* g, const char* text) { g->ov_text = text; }
