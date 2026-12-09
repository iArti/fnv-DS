#include "pal_occlusion.h"
// Native front end for the Linux host (FNV_GFX=1 builds): an SDL2 window with a GLES 3 context, and a renderer thread
// that consumes the PAL's Direct3D 9 command ring (pal_d3d9.h) the way web/recomp/renderer.js does in the browser.
//
// Layout: the renderer thread owns SDL and GL. The game's back buffer is an offscreen framebuffer; Present blits it to
// the window. Everything is drawn with Y flipped (gl_Position.y negated, viewports in D3D's top-left convention), so
// render targets hold rows top-down as D3D textures do and sampling needs no flip; the Present blit flips once.
//
// FNV_HEADLESS=1 turns the front end off (draws dropped as in the headless build). FNV_GFX_LOG=1 logs unhandled ops.
#include <SDL.h>
#include <GLES3/gl3.h>

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <time.h>
bool fnv_fps_counter();   // fnv_hooks.cpp: Settings > Display > FPS Counter
#include <unistd.h>

#include <atomic>
#include <string>

#include "pal_d3d9.h"
#include "gfx_gles.h"
#include "pal_sound.h"
void pal_dshow_enable_sink();
void pal_vorbis_enable_decoder();

namespace {
SDL_Window* g_win;
SDL_GLContext g_ctx;
int g_win_w = 640, g_win_h = 480;

void glog(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void glog(const char* fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    fnv_host_log(buf);
}

double now_s()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

void open_pad();

// ---- audio: SDL drains the DirectSound mixer's ring (pal_sound.h: 48 kHz stereo float, free-running counters) -------
// The mixer (pal_dsound.cpp) keeps write - read near `target` frames and moves the buffers' play cursors with what
// it mixes, so streaming follows the device. Underruns play silence. FNV_AUDIO=0: no sink (the mixer is then off
// and play cursors run on the clock, as before).
SDL_AudioDeviceID g_audio_dev;
uint64_t g_audio_underruns;

void audio_callback(void*, Uint8* stream, int len)
{
    PalAudioRing* r = pal_sound_ring();
    float* out = (float*)stream;
    uint32_t want = (uint32_t)len / 8;
    uint32_t rd = __atomic_load_n(&r->read, __ATOMIC_ACQUIRE), wr = __atomic_load_n(&r->write, __ATOMIC_ACQUIRE);
    uint32_t have = wr - rd, n = have < want ? have : want;
    const float* ring = (const float*)(uintptr_t)r->data;
    for (uint32_t i = 0; i < n; ++i)
    {
        uint32_t at = (rd + i) % r->frames;
        out[2 * i] = ring[2 * at];
        out[2 * i + 1] = ring[2 * at + 1];
    }
    if (n < want) { memset(out + 2 * n, 0, (want - n) * 8); ++g_audio_underruns; }
    __atomic_store_n(&r->read, rd + n, __ATOMIC_RELEASE);
    static float peak[2];                    // level report every 5 s (is anything audible? left vs right?)
    static uint32_t frames;
    for (uint32_t i = 0; i < 2 * n; ++i) { float a = fabsf(out[i]); if (a > peak[i & 1]) peak[i & 1] = a; }
    frames += want;
    if (frames >= 5 * PAL_AUDIO_RATE)
    {
        glog("[audio] peak L %.3f R %.3f, underruns %llu, queued %u frames\n", peak[0], peak[1], (unsigned long long)g_audio_underruns,
             wr - (rd + n));
        peak[0] = peak[1] = 0; frames = 0;
    }
}

bool audio_wanted() { return !(getenv("FNV_AUDIO") && !atoi(getenv("FNV_AUDIO"))); }

void open_audio()
{
    if (!audio_wanted()) return;
    if (SDL_InitSubSystem(SDL_INIT_AUDIO) != 0) { glog("[audio] SDL audio init failed: %s\n", SDL_GetError()); return; }
    SDL_AudioSpec want{}, have{};
    want.freq = PAL_AUDIO_RATE;
    want.format = AUDIO_F32SYS;
    want.channels = 2;
    want.samples = 1024;                    // ~21 ms per callback
    want.callback = audio_callback;
    g_audio_dev = SDL_OpenAudioDevice(nullptr, 0, &want, &have, 0);   // SDL converts if the device differs
    if (!g_audio_dev) { glog("[audio] SDL_OpenAudioDevice failed: %s\n", SDL_GetError()); return; }
    glog("[audio] %s: %d Hz, %d channels, %d-frame buffer\n", SDL_GetCurrentAudioDriver(), have.freq, have.channels, have.samples);
    SDL_PauseAudioDevice(g_audio_dev, 0);
}

bool open_window()
{
    if (!getenv("SDL_VIDEODRIVER") && getenv("WAYLAND_DISPLAY")) setenv("SDL_VIDEODRIVER", "wayland", 0);
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS | SDL_INIT_GAMECONTROLLER) != 0)
    {
        glog("[gfx] SDL_Init failed: %s\n", SDL_GetError());
        return false;
    }
    open_audio();
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 0);              // the back buffer is an FBO with its own depth
    if (const char* w = getenv("FNV_WIDTH")) g_win_w = atoi(w);
    if (const char* h = getenv("FNV_HEIGHT")) g_win_h = atoi(h);
    const int displays = SDL_GetNumVideoDisplays();
    int position = SDL_WINDOWPOS_UNDEFINED;
    for (int i = 0; i < displays; ++i)
    {
        const char* name = SDL_GetDisplayName(i);
        SDL_Rect bounds{};
        SDL_GetDisplayBounds(i, &bounds);
        glog("[gfx] display %d: %s (%dx%d at %d,%d)\n", i, name ? name : "unknown",
             bounds.w, bounds.h, bounds.x, bounds.y);
    }
    if (const char* selection = getenv("FNV_DISPLAY_INDEX"))
    {
        char* end = nullptr;
        const long index = strtol(selection, &end, 10);
        if (end != selection && !*end && index >= 0 && index < displays)
        {
            position = SDL_WINDOWPOS_CENTERED_DISPLAY(static_cast<int>(index));
            glog("[gfx] requesting display %ld\n", index);
        }
        else glog("[gfx] invalid FNV_DISPLAY_INDEX=%s; using compositor default\n", selection);
    }
    g_win = SDL_CreateWindow("Fallout: New Vegas", position, position, g_win_w, g_win_h,
                             SDL_WINDOW_OPENGL | SDL_WINDOW_FULLSCREEN_DESKTOP);
    if (!g_win)
    {
        glog("[gfx] SDL_CreateWindow failed: %s\n", SDL_GetError());
        return false;
    }
    g_ctx = SDL_GL_CreateContext(g_win);
    if (!g_ctx)
    {
        glog("[gfx] SDL_GL_CreateContext failed: %s\n", SDL_GetError());
        return false;
    }
    SDL_GL_MakeCurrent(g_win, g_ctx);
    SDL_GL_SetSwapInterval(getenv("FNV_VSYNC") ? atoi(getenv("FNV_VSYNC")) : 0);
    SDL_GL_GetDrawableSize(g_win, &g_win_w, &g_win_h);
    glog("[gfx] actual SDL display index: %d\n", SDL_GetWindowDisplayIndex(g_win));
    SDL_ShowCursor(SDL_DISABLE);
    open_pad();
    glog("[gfx] %s, %s, %s; window %dx%d (video driver %s)\n", (const char*)glGetString(GL_VENDOR),
         (const char*)glGetString(GL_RENDERER), (const char*)glGetString(GL_VERSION), g_win_w, g_win_h,
         SDL_GetCurrentVideoDriver());
    return true;
}

// ---- the device's controller as XInput pad 0 -------------------------------------------------------------------------------
// Use SDL's standard controller API and the ROCKNIX mapping database; do not hardcode a device GUID.
// The game handles pads itself (bUse Joystick, set by the preset): button prompts, analog movement, rumble. Holding the
// guide (Menu) button for 2 s quits. Rumble is off unless FNV_RUMBLE=1 (user request: the device's motor could be left
// running continuously, e.g. when the game stops re-sending or stalls, and may be damaged); the motor is also
// explicitly stopped when the pad opens.
SDL_GameController* g_pad;
std::atomic<uint32_t> g_rumble{0xffffffffu};    // pending XInputSetState (left | right << 16), applied on this thread
double g_guide_since;

void pad_rumble(uint32_t left, uint32_t right) { g_rumble = (left & 0xffff) | right << 16; }

void open_pad()
{
    static bool mapped;
    if (!mapped)
    {
        mapped = true;
        const char* files[] = {getenv("SDL_GAMECONTROLLERCONFIG_FILE"), "/usr/config/SDL-GameControllerDB/gamecontrollerdb.txt",
                               "/storage/.config/SDL-GameControllerDB/gamecontrollerdb.txt"};
        for (const char* f : files)
            if (f && access(f, R_OK) == 0)
            {
                int n = SDL_GameControllerAddMappingsFromFile(f);
                glog("[pad] %d mappings from %s\n", n, f);
                break;
            }
    }
    if (g_pad || (getenv("FNV_PAD") && !atoi(getenv("FNV_PAD")))) return;   // FNV_PAD=0: no controller
    for (int i = 0; i < SDL_NumJoysticks(); ++i)
    {
        if (!SDL_IsGameController(i))
        {
            char guid[33]{};
            SDL_JoystickGetGUIDString(SDL_JoystickGetDeviceGUID(i), guid, sizeof guid);
            const char* name = SDL_JoystickNameForIndex(i);
            glog("[pad] unmapped joystick %d: %s (%s)\n", i, name ? name : "unknown", guid);
            continue;
        }
        if ((g_pad = SDL_GameControllerOpen(i)))
        {
            static const bool rumble = getenv("FNV_RUMBLE") && atoi(getenv("FNV_RUMBLE"));
            SDL_GameControllerRumble(g_pad, 0, 0, 0);
            g_pal_gamepad_rumble = rumble ? pad_rumble : nullptr;   // null: XInputSetState reports no vibration support
            glog("[pad] %s (joystick %d), rumble %s\n", SDL_GameControllerName(g_pad), i, rumble ? "on" : "off");
            return;
        }
    }
}

int16_t axis(SDL_GameControllerAxis a, bool flip)
{
    int v = SDL_GameControllerGetAxis(g_pad, a);
    if (flip) v = -v - 1;                       // SDL: down is positive; XInput: up is positive
    return (int16_t)(v < -32768 ? -32768 : v > 32767 ? 32767 : v);
}

void poll_pad()
{
    if (!g_pad) { fnv_gamepad(0, 0, 0, 0); return; }
    static const struct { SDL_GameControllerButton b; uint32_t x; } kMap[] = {
        {SDL_CONTROLLER_BUTTON_DPAD_UP, 0x0001}, {SDL_CONTROLLER_BUTTON_DPAD_DOWN, 0x0002},
        {SDL_CONTROLLER_BUTTON_DPAD_LEFT, 0x0004}, {SDL_CONTROLLER_BUTTON_DPAD_RIGHT, 0x0008},
        {SDL_CONTROLLER_BUTTON_START, 0x0010}, {SDL_CONTROLLER_BUTTON_BACK, 0x0020},
        {SDL_CONTROLLER_BUTTON_LEFTSTICK, 0x0040}, {SDL_CONTROLLER_BUTTON_RIGHTSTICK, 0x0080},
        {SDL_CONTROLLER_BUTTON_LEFTSHOULDER, 0x0100}, {SDL_CONTROLLER_BUTTON_RIGHTSHOULDER, 0x0200},
        {SDL_CONTROLLER_BUTTON_A, 0x1000}, {SDL_CONTROLLER_BUTTON_B, 0x2000},
        {SDL_CONTROLLER_BUTTON_X, 0x4000}, {SDL_CONTROLLER_BUTTON_Y, 0x8000}};
    // Nintendo-style handhelds use printed labels (A right, B bottom, X top, Y left) while SDL maps by position (Xbox:
    // A bottom): by default swap A/B and X/Y so the button printed A is the game's A and prompts match the labels.
    // FNV_PAD_LAYOUT=position keeps SDL's positional (Xbox) layout.
    static const bool by_label = !(getenv("FNV_PAD_LAYOUT") && !strcmp(getenv("FNV_PAD_LAYOUT"), "position"));
    uint32_t buttons = 0;
    for (const auto& m : kMap)
        if (SDL_GameControllerGetButton(g_pad, m.b)) buttons |= m.x;
    if (by_label)
        buttons = (buttons & 0x0fff) | (buttons & 0x1000) << 1 | (buttons & 0x2000) >> 1 |
                  (buttons & 0x4000) << 1 | (buttons & 0x8000) >> 1;
    // triggers: 0..32767 -> 0..255
    uint32_t lt = SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_TRIGGERLEFT) >> 7;
    uint32_t rt = SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) >> 7;
    buttons |= (lt > 255 ? 255 : lt) << 16 | (rt > 255 ? 255 : rt) << 24;
    uint32_t left = (uint16_t)axis(SDL_CONTROLLER_AXIS_LEFTX, false) | (uint32_t)(uint16_t)axis(SDL_CONTROLLER_AXIS_LEFTY, true) << 16;
    uint32_t right = (uint16_t)axis(SDL_CONTROLLER_AXIS_RIGHTX, false) | (uint32_t)(uint16_t)axis(SDL_CONTROLLER_AXIS_RIGHTY, true) << 16;
    fnv_gamepad(1, buttons, left, right);
    uint32_t r = g_rumble.exchange(0xffffffffu);
    if (r != 0xffffffffu) SDL_GameControllerRumble(g_pad, r & 0xffff, r >> 16, (r ? 1000 : 0));   // the game re-sends while it lasts
    if (SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_GUIDE))
    {
        if (!g_guide_since) g_guide_since = now_s();
        else if (now_s() - g_guide_since > 2) { glog("[pad] guide held: quitting\n"); _exit(0); }
    }
    else g_guide_since = 0;
}

void pump_events()
{
    SDL_Event e;
    while (SDL_PollEvent(&e))
    {
        if (e.type == SDL_QUIT) _exit(0);
        else if (e.type == SDL_CONTROLLERDEVICEADDED) open_pad();
        else if (e.type == SDL_CONTROLLERDEVICEREMOVED && g_pad &&
                 e.cdevice.which == SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(g_pad)))
        {
            glog("[pad] disconnected\n");
            SDL_GameControllerClose(g_pad);
            g_pad = nullptr;
            g_pal_gamepad_rumble = nullptr;
            open_pad();
        }
    }
    poll_pad();
}

// ---- the fps overlay (Settings > Display > FPS Counter; FNV_FPS=0 hides it): every 0.5 s from the game thread's Present statistics (pal_d3d9.cpp):
// "FPS" frames presented per second; "CPU" what the game thread alone would reach: frames per second of its own work,
// that is frame time minus the time it spent blocked on the renderer/GPU (at Present and on a full command ring)
extern "C" uint64_t* fnv_present_stats();

// GPU utilization from the Mali blob's DVFS counters (debugfs, root): cumulative busy and idle time; -1 if unreadable
// (other drivers, no debugfs). FNV_GPU_UTIL_FILE overrides the path.
double gpu_util()
{
    static const char* path = getenv("FNV_GPU_UTIL_FILE") ? getenv("FNV_GPU_UTIL_FILE") : "/sys/kernel/debug/mali0/dvfs_utilization";
    static bool dead;
    static unsigned long long last_busy, last_idle;
    if (dead) return -1;
    FILE* f = fopen(path, "r");
    if (!f) { dead = true; return -1; }
    unsigned long long busy = 0, idle = 0;
    int n = fscanf(f, " busy_time: %llu idle_time: %llu", &busy, &idle);
    fclose(f);
    if (n != 2) { dead = true; return -1; }
    double u = -1;
    if (last_busy && busy >= last_busy && idle >= last_idle && busy + idle > last_busy + last_idle)
        u = 100.0 * (double)(busy - last_busy) / (double)(busy - last_busy + idle - last_idle);
    last_busy = busy; last_idle = idle;
    return u;
}

void update_overlay(Gles* gl)
{
    static double last_t;
    static uint64_t last[3];
    static bool shown;
    if (!fnv_fps_counter())                    // Settings > Display > FPS Counter (FNV_FPS=0 also hides it)
    {
        if (shown) { gles_overlay(gl, ""); shown = false; last_t = 0; }
        return;
    }
    shown = true;
    double t = now_s();
    if (t - last_t < 0.5) return;
    volatile uint64_t* st = fnv_present_stats();
    uint64_t cur[3] = {st[0], st[1], st[2]};
    if (last_t > 0 && cur[0] > last[0])
    {
        double frames = (double)(cur[0] - last[0]), us = (double)(cur[1] - last[1]), wait = (double)(cur[2] - last[2]);
        double fps = frames * 1e6 / us, cpu = us - wait > 0 ? frames * 1e6 / (us - wait) : 0;
        char b[64];
        double g = gpu_util();
        if (g >= 0) snprintf(b, sizeof b, "%.1f FPS  CPU %.1f  GPU %.0f%%", fps, cpu > 999 ? 999.0 : cpu, g);
        else snprintf(b, sizeof b, "%.1f FPS  CPU %.1f", fps, cpu > 999 ? 999.0 : cpu);
        gles_overlay(gl, b);
    }
    last_t = t;
    memcpy(last, cur, sizeof last);
}

void renderer_thread(void*)
{
    if (!open_window())
    {
        glog("[gfx] no window: dropping draws\n");
        gfx_drain_forever();
        return;
    }
    Gles* gl = gles_create(g_win_w, g_win_h);
    D3dRing* r = pal_d3d_ring();
    pthread_setname_np(pthread_self(), "gfx");
    // where the renderer thread's time goes, logged every 300 frames: waiting for packets, the Present blit + swap,
    // and the rest (executing packets)
    double t_idle = 0, t_swap = 0, t_frame0 = now_s();
    uint32_t nframes = 0;
    for (;;)
    {
        uint32_t rd = r->read, w = __atomic_load_n(&r->write, __ATOMIC_ACQUIRE);
        if (rd == w)
        {
            double t0 = now_s();
            usleep(200);
            t_idle += now_s() - t0;
            continue;
        }
        uint32_t op = M32(r->data + rd), len = M32(r->data + rd + 4);
        if (op == OP_WRAP)
        {
            __atomic_store_n(&r->read, 0u, __ATOMIC_RELEASE);
            continue;
        }
        const uint32_t* p = (const uint32_t*)(uintptr_t)(r->data + rd + 8);
        gles_packet(gl, op, p, len);
        if (op == OP_PRESENT)
        {
            double t0 = now_s();
            update_overlay(gl);
            gles_present(gl);
            SDL_GL_SwapWindow(g_win);
            pump_events();
            t_swap += now_s() - t0;
            if (++nframes == 300)
            {
                double total = now_s() - t_frame0;
                glog("[gfx] renderer: %.1f fps; per frame %.1f ms = %.1f idle (waiting for the game) + %.1f present/swap + %.1f packets\n",
                     nframes / total, 1000 * total / nframes, 1000 * t_idle / nframes, 1000 * t_swap / nframes,
                     1000 * (total - t_idle - t_swap) / nframes);
                nframes = 0; t_idle = t_swap = 0; t_frame0 = now_s();
            }
        }
        __atomic_store_n(&r->read, rd + 8 + len, __ATOMIC_RELEASE);
        if (op == OP_PRESENT) __atomic_add_fetch(&r->frames_done, 1, __ATOMIC_RELEASE);
    }
}
}  // namespace

void gfx_drain_forever()
{
    D3dRing* r = pal_d3d_ring();
    for (;;)
    {
        uint32_t rd = r->read, w = __atomic_load_n(&r->write, __ATOMIC_ACQUIRE);
        if (rd == w) { usleep(500); continue; }
        uint32_t op = M32(r->data + rd), len = M32(r->data + rd + 4);
        if (op == OP_WRAP) { __atomic_store_n(&r->read, 0u, __ATOMIC_RELEASE); continue; }
        if (op == OP_PRESENT) __atomic_add_fetch(&r->frames_done, 1, __ATOMIC_RELEASE);
        __atomic_store_n(&r->read, rd + 8 + len, __ATOMIC_RELEASE);
    }
}

bool fnv_linux_frontend_enabled() { return !getenv("FNV_HEADLESS"); }
// Conservative starting preset for hardware validation: disable costly effects, reduce draw distance,
// and scale a 480x360 internal framebuffer to the screen.
// Used when FNV_INI is not set; FNV_GFX_PRESET=none turns it off. (Headless runs keep the INI as it is.)
const char kLowPreset[] =
    "bImageSpaceEffects:Display=1;bUseRefractionShader:Display=0;bUseWaterRefractions:Water=0;bUseBlurShader:BlurShader=0;"
    "uGridsToLoad:General=3;bUseWaterReflections:Water=0;bDoActorShadows:Display=0;bDoCanopyShadowPass:Display=0;"
    "bDoTallGrassEffect:Display=0;iMinGrassSize:Grass=400;fLODFadeOutMultObjects:LOD=2;fLODFadeOutMultItems:LOD=1;"
    "fLODFadeOutMultActors:LOD=3;iSize W:Display=480;iSize H:Display=360;bUse Joystick:Controls=1";

void fnv_linux_frontend_start()
{
    const char* preset = getenv("FNV_GFX_PRESET");
    if (!getenv("FNV_INI") && !(preset && !strcmp(preset, "none")))
    {
        // the preset only answers settings the player has not saved through the game's menus (pal_kernel.cpp
        // ini_lookup); FNV_INI_EXTRA still overrides everything (tests, archive invalidation for loose-file mods)
        setenv("FNV_INI_PRESET", kLowPreset, 1);
        // image space only while a menu is open (the Pip-Boy screen and menu backdrops need it): ~5% faster in the
        // world (user's Goodsprings save 16.4 -> 17.2 fps). The default when neither FNV_IMAGESPACE nor the
        // Settings > Display "Image Space" option (port.ini) says otherwise.
        setenv("FNV_IMAGESPACE_DEFAULT", "menus", 0);
        // occlusion culling against the previous frames' depth (pal_occlusion.h): on unless FNV_OCCLUSION=0
        if (!getenv("FNV_OCCLUSION")) g_pal_occlusion = true;
        glog("[gfx] low settings preset (FNV_GFX_PRESET=none to turn off)%s\n", getenv("FNV_INI_EXTRA") ? " + FNV_INI_EXTRA" : "");
    }
    // texture uploads travel through the ring (a 2048x2048 DXT5 level is 4 MB); the ring is zero-filled guest-arena
    // memory and its write pointer sweeps all of it within minutes, so it is fully resident. 32 MB is 8x the largest
    // level and measured -38 MB of arena with no drops; FNV_RING_MB overrides (a packet larger than the ring is
    // dropped, logged as a gap).
    {
        uint32_t ring_mb = 32;
        if (const char* e = getenv("FNV_RING_MB")) ring_mb = ring_mb ? (uint32_t)atoi(e) : 32;
        if (ring_mb < 8) ring_mb = 8;
        if (ring_mb > 256) ring_mb = 256;
        pal_d3d_enable_ring(ring_mb << 20);
    }
    // the DirectSound mixer, before the game creates buffers: ~85 ms of mixed audio ahead of the device (the mixer
    // keeps real time on its own until the SDL device starts reading)
    if (audio_wanted())
    {
        pal_sound_enable(16384, 4096);
        pal_dshow_enable_sink();            // music: libmpg123 decodes the tracks the DirectShow graphs run
        pal_vorbis_enable_decoder();        // voices: libvorbisfile decodes the Ogg lines (pal_user.cpp)
    }
    fnv_host_spawn(renderer_thread, nullptr);
}
