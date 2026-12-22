#include "orfd_hal.hpp"
#include "osd_ui.hpp"

#include <psp2/audioout.h>
#include <psp2/ctrl.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/power.h>
#include <psp2/rtc.h>
#include <vita2d.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <memory>
#include <string>
#include <vector>

// Explicit PS Vita main thread stack & newlib heap sizing for real hardware stability:
// - 4 MiB main stack handles deep lifted RPG call graphs without stack overflow
// - 96 MiB user heap cleanly fits preloaded 25 MB OR.DAT + 4 MB EMS + audio & GPU buffers
extern "C" {
int sceUserMainThreadStackSize = 4 * 1024 * 1024;
unsigned int _newlib_heap_size_user = 96 * 1024 * 1024;
}

namespace orfd::recomp {
extern int g_orfd_walk_speed_mode;
extern bool g_orfd_overworld_no_encounter;
extern bool g_orfd_smooth_scroll_enabled;
namespace mod_opening { ModuleDescriptor descriptor(); }
namespace mod_ortitle { ModuleDescriptor descriptor(); }
namespace mod_ending  { ModuleDescriptor descriptor(); }
namespace mod_orfield { ModuleDescriptor descriptor(); }
namespace mod_orbtl   { ModuleDescriptor descriptor(); }
namespace mod_sfight  { ModuleDescriptor descriptor(); }
namespace mod_nekorun { ModuleDescriptor descriptor(); }
namespace clean_title   { ModuleDescriptor descriptor(); }
namespace clean_opening { ModuleDescriptor descriptor(); }
namespace clean_ending  { ModuleDescriptor descriptor(); }
} // namespace orfd::recomp

namespace {

constexpr int kScreenW = 960;
constexpr int kScreenH = 544;
constexpr int kGameW   = 640;
constexpr int kGameH   = 400;

std::atomic<bool> g_power_resumed{false};
std::atomic<bool> g_power_suspending{false};

int power_resume_cb(int /*notifyId*/, int /*notifyCount*/, int powerInfo, void* /*common*/) {
    if (powerInfo & (SCE_POWER_CB_SYSTEM_SUSPEND | SCE_POWER_CB_APP_SUSPEND |
                     SCE_POWER_CB_LOW_BATTERY_SUSPEND | SCE_POWER_CB_LOW_BATTERY)) {
        g_power_suspending.store(true);
    }
    if (powerInfo & (SCE_POWER_CB_APP_RESUME | SCE_POWER_CB_APP_RESUMING |
                     SCE_POWER_CB_SYSTEM_RESUME | SCE_POWER_CB_SYSTEM_RESUMING)) {
        g_power_resumed.store(true);
    }
    return 0;
}

bool file_exists(const std::string& path) {
    SceIoStat st{};
    return sceIoGetstat(path.c_str(), &st) >= 0;
}

// Native PS Vita kernel thread audio pump pinned exclusively to CPU Core 1 (0x20000):
// - Opens native SCE_AUDIO_OUT_PORT_TYPE_MAIN @ 48000 Hz stereo with 2048-sample grain (42.7 ms headroom)
//   so PS Vita hardware DAC & Vita3K SDL/Cubeb output directly with ZERO host resampling or BGM ALC pumping!
// - Triple-buffered 64-byte-aligned ping-pong DMA ring (never overwrites an in-flight buffer!)
// - Zero-drift integer Catmull-Rom 44.1k->48k + 8-tap half-band FIR + Core-2 RAM track cache inside AudioEngine.
class VitaAudioThread {
public:
    explicit VitaAudioThread(orfd::recomp::AudioEngine& engine) : engine_(engine) {}
    ~VitaAudioThread() { stop(); }

    bool start() {
        if (thid_ >= 0) return true;
        running_.store(true);
        // Priority 0x60 = high real-time audio priority on Core 1 (never starved by Core 0/2!)
        thid_ = sceKernelCreateThread("orfd_audio", &VitaAudioThread::thread_entry,
                                      0x60, 0x20000, 0, 0x20000, nullptr);
        if (thid_ < 0) {
            running_.store(false);
            return false;
        }
        VitaAudioThread* self = this;
        if (sceKernelStartThread(thid_, sizeof(self), &self) < 0) {
            sceKernelDeleteThread(thid_);
            thid_ = -1;
            running_.store(false);
            return false;
        }
        return true;
    }

    bool stop() {
        bool clean = true;
        if (running_.exchange(false)) {
            if (thid_ >= 0) {
                SceUInt timeout = 500000u; // 500 ms bounded wait (~11 audio grains)
                const int wrc = sceKernelWaitThreadEnd(thid_, nullptr, &timeout);
                if (wrc >= 0) {
                    sceKernelDeleteThread(thid_);
                } else {
                    clean = false;
                }
                thid_ = -1;
            }
        }
        return clean;
    }

private:
    static constexpr int kGrain = 2048; // 42.7 ms @ 48 kHz (multiple of 64, eliminates Overworld underruns!)
    static constexpr int kRingSlots = 3;
    struct alignas(64) AudioGrainBuf {
        int16_t pcm[kGrain * 2]{};
    };

    static int thread_entry(SceSize args, void* argp) {
        if (args < sizeof(VitaAudioThread*) || !argp) return 0;
        VitaAudioThread* self = nullptr;
        std::memcpy(&self, argp, sizeof(self));
        if (self) self->run();
        return 0;
    }

    void run() {
        // Prefer native PS Vita MAIN port @ 48000 Hz stereo (zero host/Vita3K resampling, immune to BGM ALC/mute!)
        int out_rate = orfd::recomp::AudioEngine::kVitaNativeRate; // 48000 Hz
        int port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_MAIN, kGrain,
                                       out_rate, SCE_AUDIO_OUT_MODE_STEREO);
        if (port < 0) {
            out_rate = orfd::recomp::AudioEngine::kOutputRate; // 44100 Hz fallback
            port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_BGM, kGrain,
                                       out_rate, SCE_AUDIO_OUT_MODE_STEREO);
            if (port >= 0) {
                sceAudioOutSetAlcMode(SCE_AUDIO_ALC_OFF);
            }
        }
        if (port < 0) return;

        int vol[2] = {SCE_AUDIO_VOLUME_0DB, SCE_AUDIO_VOLUME_0DB};
        sceAudioOutSetVolume(port,
            static_cast<SceAudioOutChannelFlag>(SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH),
            vol);

        // Triple-buffered ping-pong DMA ring (hardware DMA reads slot N while CPU mixes slot N+1!)
        auto ring = std::make_unique<AudioGrainBuf[]>(kRingSlots);
        int slot = 0;
        while (running_.load()) {
            int16_t* dst = ring[slot].pcm;
            engine_.mix_stereo(dst, kGrain, out_rate);
            sceAudioOutOutput(port, dst);
            slot = (slot + 1) % kRingSlots;
        }
        sceAudioOutOutput(port, nullptr); // Flush final queued DMA buffer before release
        sceAudioOutReleasePort(port);
    }

    orfd::recomp::AudioEngine& engine_;
    std::atomic<bool> running_{false};
    SceUID thid_ = -1;
};

// Hardware-scaled vita2d GPU renderer using A8B8G8R8 triple-buffered ring textures +
// CPU shadow framebuffer (for O(dirty_rows) ARM32 NEON scanout) +
// 60Hz 3-layer sub-pixel smooth-scroll compositor (clean panorama + locked hero + scrolling fg) +
// triple-buffered cached Chinese OSD/Toast/FPS textures!
class VitaGpuDisplay {
public:
    static constexpr int kRingCount = 3;
    static constexpr int kPanoPad   = 16;
    static constexpr int kPanoW     = kGameW + kPanoPad * 2; // 672 (32px aligned)
    static constexpr int kPanoH     = kGameH + kPanoPad * 2; // 432
    static constexpr int kHeroMax   = 128;
    static constexpr int kFgMax     = 160;

    bool init() {
        vita2d_init();
        vita2d_set_clear_color(RGBA8(0, 0, 0, 255));
        vita2d_set_vblank_wait(1);
        shadow_abgr_.assign(static_cast<size_t>(kGameW) * kGameH, 0xFF000000u);
        prev_clean_bg_.assign(static_cast<size_t>(kGameW) * kGameH, 0xFF000000u);
        cur_clean_bg_.assign(static_cast<size_t>(kGameW) * kGameH, 0xFF000000u);
        hero_buf_.assign(static_cast<size_t>(kHeroMax) * kHeroMax, 0u);
        fg_buf_.assign(static_cast<size_t>(kFgMax) * kFgMax, 0u);
        toast_buf_.assign(static_cast<size_t>(orfd::osd::kToastW) * orfd::osd::kToastH, 0u);
        fps_buf_.assign(static_cast<size_t>(orfd::osd::kFpsW) * orfd::osd::kFpsH, 0u);
        splash_buf_.assign(static_cast<size_t>(orfd::osd::kSplashW) * orfd::osd::kSplashH, 0u);
        for (int i = 0; i < kRingCount; ++i) {
            tex_[i] = vita2d_create_empty_texture(kGameW, kGameH);
            if (!tex_[i]) return false;
            vita2d_texture_set_filters(tex_[i], SCE_GXM_TEXTURE_FILTER_LINEAR, SCE_GXM_TEXTURE_FILTER_LINEAR);
            stride_px_[i] = static_cast<int>(vita2d_texture_get_stride(tex_[i]) / 4u);

            pano_tex_[i] = vita2d_create_empty_texture(kPanoW, kPanoH);
            if (pano_tex_[i]) {
                vita2d_texture_set_filters(pano_tex_[i], SCE_GXM_TEXTURE_FILTER_LINEAR, SCE_GXM_TEXTURE_FILTER_LINEAR);
                pano_stride_px_[i] = static_cast<int>(vita2d_texture_get_stride(pano_tex_[i]) / 4u);
            }
            hero_tex_[i] = vita2d_create_empty_texture(kHeroMax, kHeroMax);
            if (hero_tex_[i]) {
                vita2d_texture_set_filters(hero_tex_[i], SCE_GXM_TEXTURE_FILTER_LINEAR, SCE_GXM_TEXTURE_FILTER_LINEAR);
                hero_stride_px_[i] = static_cast<int>(vita2d_texture_get_stride(hero_tex_[i]) / 4u);
            }
            fg_tex_[i] = vita2d_create_empty_texture(kFgMax, kFgMax);
            if (fg_tex_[i]) {
                vita2d_texture_set_filters(fg_tex_[i], SCE_GXM_TEXTURE_FILTER_LINEAR, SCE_GXM_TEXTURE_FILTER_LINEAR);
                fg_stride_px_[i] = static_cast<int>(vita2d_texture_get_stride(fg_tex_[i]) / 4u);
            }

            osd_tex_[i] = vita2d_create_empty_texture(orfd::osd::kOsdW, orfd::osd::kOsdH);
            if (osd_tex_[i]) {
                vita2d_texture_set_filters(osd_tex_[i], SCE_GXM_TEXTURE_FILTER_POINT, SCE_GXM_TEXTURE_FILTER_POINT);
                osd_stride_px_[i] = static_cast<int>(vita2d_texture_get_stride(osd_tex_[i]) / 4u);
            }
            toast_tex_[i] = vita2d_create_empty_texture(orfd::osd::kToastW, orfd::osd::kToastH);
            if (toast_tex_[i]) {
                vita2d_texture_set_filters(toast_tex_[i], SCE_GXM_TEXTURE_FILTER_POINT, SCE_GXM_TEXTURE_FILTER_POINT);
                toast_stride_px_[i] = static_cast<int>(vita2d_texture_get_stride(toast_tex_[i]) / 4u);
            }
            fps_tex_[i] = vita2d_create_empty_texture(orfd::osd::kFpsW, orfd::osd::kFpsH);
            if (fps_tex_[i]) {
                vita2d_texture_set_filters(fps_tex_[i], SCE_GXM_TEXTURE_FILTER_POINT, SCE_GXM_TEXTURE_FILTER_POINT);
                fps_stride_px_[i] = static_cast<int>(vita2d_texture_get_stride(fps_tex_[i]) / 4u);
            }
        }
        splash_tex_ = vita2d_create_empty_texture(orfd::osd::kSplashW, orfd::osd::kSplashH);
        if (splash_tex_) {
            vita2d_texture_set_filters(splash_tex_, SCE_GXM_TEXTURE_FILTER_POINT, SCE_GXM_TEXTURE_FILTER_POINT);
            splash_stride_px_ = static_cast<int>(vita2d_texture_get_stride(splash_tex_) / 4u);
        }
        // Pre-bake invariant OSD lacquer/gold frame & footer ONCE in cached CPU RAM (instant first OSD open!)
        osd_cache_.init();
        return true;
    }

    // Pre-warm all 3 triple-buffered OSD ring slots at boot so even the very first open & switches only blit dirty rows!
    void warm_osd(const orfd::osd::OsdState& osd) {
        for (int i = 0; i < kRingCount; ++i) {
            if (!osd_tex_[i]) continue;
            uint32_t* dst = static_cast<uint32_t*>(vita2d_texture_get_datap(osd_tex_[i]));
            osd_cache_.render_to_ring(dst, osd_stride_px_[i], i, osd);
        }
        osd_last_idx_ = 0;
        osd_cur_ = 1 % kRingCount;
        has_osd_uploaded_ = (osd_tex_[0] != nullptr);
    }

    void shutdown() {
        vita2d_wait_rendering_done();
        for (int i = 0; i < kRingCount; ++i) {
            if (tex_[i])       { vita2d_free_texture(tex_[i]);       tex_[i] = nullptr; }
            if (pano_tex_[i])  { vita2d_free_texture(pano_tex_[i]);  pano_tex_[i] = nullptr; }
            if (hero_tex_[i])  { vita2d_free_texture(hero_tex_[i]);  hero_tex_[i] = nullptr; }
            if (fg_tex_[i])    { vita2d_free_texture(fg_tex_[i]);    fg_tex_[i] = nullptr; }
            if (osd_tex_[i])   { vita2d_free_texture(osd_tex_[i]);   osd_tex_[i] = nullptr; }
            if (toast_tex_[i]) { vita2d_free_texture(toast_tex_[i]); toast_tex_[i] = nullptr; }
            if (fps_tex_[i])   { vita2d_free_texture(fps_tex_[i]);   fps_tex_[i] = nullptr; }
        }
        if (splash_tex_) { vita2d_free_texture(splash_tex_); splash_tex_ = nullptr; }
        vita2d_fini();
    }

    void apply_filter(bool linear) {
        linear_ = linear;
        const auto f = linear_ ? SCE_GXM_TEXTURE_FILTER_LINEAR : SCE_GXM_TEXTURE_FILTER_POINT;
        for (int i = 0; i < kRingCount; ++i) {
            if (tex_[i])      vita2d_texture_set_filters(tex_[i], f, f);
            if (pano_tex_[i]) vita2d_texture_set_filters(pano_tex_[i], f, f);
            if (hero_tex_[i]) vita2d_texture_set_filters(hero_tex_[i], f, f);
            if (fg_tex_[i])   vita2d_texture_set_filters(fg_tex_[i], f, f);
        }
    }

    void invalidate_smooth_scroll() {
        smooth_active_ = false;
        has_prev_clean_bg_ = false;
        if (tex_stale_ && has_uploaded_ && tex_[cur_]) {
            blit_cpu_to_tex(tex_[cur_], stride_px_[cur_], shadow_abgr_.data(), kGameW, kGameH);
            last_uploaded_idx_ = cur_;
            cur_ = (cur_ + 1) % kRingCount;
            tex_stale_ = false;
        }
    }

    void show_toast(const std::string& msg) {
        vita2d_texture* t = toast_tex_[toast_cur_];
        if (!t) return;
        orfd::osd::render_toast_pill(toast_buf_.data(), orfd::osd::kToastW, msg.c_str());
        blit_cpu_to_tex(t, toast_stride_px_[toast_cur_], toast_buf_.data(),
                        orfd::osd::kToastW, orfd::osd::kToastH);
        toast_last_idx_ = toast_cur_;
        toast_cur_ = (toast_cur_ + 1) % kRingCount;
        toast_frames_ = 90; // 1.5 seconds at 60 Hz
    }

    void reset_clock() {
        next_present_us_ = 0;
        last_present_us_ = 0;
        fps_window_start_us_ = 0;
        fps_frame_cnt_ = 0;
    }

    // Immediate Chinese cold-boot loading screen (<50ms after launch, eliminates dead black screen!)
    void draw_boot_splash(const char* subtitle) {
        if (splash_tex_) {
            orfd::osd::render_boot_splash(splash_buf_.data(), orfd::osd::kSplashW, subtitle);
            blit_cpu_to_tex(splash_tex_, splash_stride_px_, splash_buf_.data(),
                            orfd::osd::kSplashW, orfd::osd::kSplashH);
        }
        vita2d_start_drawing();
        vita2d_clear_screen();
        if (splash_tex_) {
            const float sx = (static_cast<float>(kScreenW) - static_cast<float>(orfd::osd::kSplashW)) * 0.5f;
            const float sy = (static_cast<float>(kScreenH) - static_cast<float>(orfd::osd::kSplashH)) * 0.5f;
            vita2d_draw_texture(splash_tex_, sx, sy);
        }
        vita2d_end_drawing();
        vita2d_swap_buffers();
    }

    void present(const orfd::recomp::VgaDevice& vga, orfd::osd::OsdState& osd, bool freeze_game = false,
                 const orfd::recomp::Machine::OrfieldSmoothStep* smooth_step = nullptr,
                 const orfd::recomp::Machine::OrfieldSpriteLayer* sprite_layer = nullptr) {
        vita2d_texture* t = tex_[last_uploaded_idx_];
        if (!freeze_game || !has_uploaded_) {
            const uint16_t disp_start = vga.display_start();
            const bool full_redraw = !has_uploaded_ || vga.palette_dirty() || disp_start != last_display_start_;

            const bool layer_ok = (sprite_layer != nullptr && sprite_layer->valid &&
                                   sprite_layer->hw > 0 && sprite_layer->hh > 0 &&
                                   sprite_layer->hw + 2 <= kHeroMax && sprite_layer->hh + 2 <= kHeroMax);
            const bool want_smooth = osd.smooth_scroll && smooth_step != nullptr &&
                                     smooth_step->active && smooth_step->step_frames > 1 &&
                                     (smooth_step->dx != 0 || smooth_step->dy != 0) &&
                                     layer_ok &&
                                     pano_tex_[pano_cur_] != nullptr && hero_tex_[pano_cur_] != nullptr;

            const bool bg_ready = (smooth_step != nullptr && smooth_step->hero_only) || has_prev_clean_bg_;
            if (want_smooth && smooth_step->flip_seq != smooth_last_flip_seq_ && bg_ready) {
                // New ORFIELD 60Hz smooth step (Camera-Pan OR Edge/Indoor Hero-Glide):
                // build hero-free Frame B, upload 672x432 panorama (dx=dy=0 when hero_only!) + hero & fg sprites!
                uint32_t pal[256];
                vga.fill_palette_abgr(pal);
                orfd::recomp::render_vga_abgr32(vga, shadow_abgr_.data(), kGameW, nullptr);
                build_clean_bg(shadow_abgr_, *sprite_layer, pal, cur_clean_bg_);

                const int idx = pano_cur_;
                const int pano_dx = smooth_step->hero_only ? 0 : smooth_step->dx;
                const int pano_dy = smooth_step->hero_only ? 0 : smooth_step->dy;
                stitch_panorama_to_tex(pano_tex_[idx], pano_stride_px_[idx],
                                       smooth_step->hero_only ? cur_clean_bg_.data() : prev_clean_bg_.data(),
                                       cur_clean_bg_.data(),
                                       pano_dx, pano_dy);

                rasterize_masked_sprite(sprite_layer->hero_idx.data(), sprite_layer->hero_mask.data(),
                                        sprite_layer->hw, sprite_layer->hh, pal, hero_buf_.data());
                blit_cpu_sub_to_tex(hero_tex_[idx], hero_stride_px_[idx],
                                    hero_buf_.data(), sprite_layer->hw + 2, sprite_layer->hh + 2);

                smooth_has_fg_ = false;
                if (sprite_layer->has_fg && fg_tex_[idx] != nullptr &&
                    sprite_layer->fw > 0 && sprite_layer->fh > 0 &&
                    sprite_layer->fw + 2 <= kFgMax && sprite_layer->fh + 2 <= kFgMax) {
                    rasterize_masked_sprite(sprite_layer->fg_idx.data(), sprite_layer->fg_mask.data(),
                                            sprite_layer->fw, sprite_layer->fh, pal, fg_buf_.data());
                    blit_cpu_sub_to_tex(fg_tex_[idx], fg_stride_px_[idx],
                                        fg_buf_.data(), sprite_layer->fw + 2, sprite_layer->fh + 2);
                    smooth_fx0_ = sprite_layer->fx0;
                    smooth_fy0_ = sprite_layer->fy0;
                    smooth_fw_  = sprite_layer->fw;
                    smooth_fh_  = sprite_layer->fh;
                    smooth_has_fg_ = true;
                }

                prev_clean_bg_.swap(cur_clean_bg_);
                has_prev_clean_bg_ = true;
                pano_last_idx_ = idx;
                pano_cur_ = (pano_cur_ + 1) % kRingCount;

                smooth_active_ = true;
                smooth_hero_only_ = smooth_step->hero_only;
                smooth_last_flip_seq_ = smooth_step->flip_seq;
                smooth_k_ = 1;
                smooth_K_ = smooth_step->step_frames;
                smooth_dx_ = smooth_step->dx;
                smooth_dy_ = smooth_step->dy;
                smooth_hx0_ = sprite_layer->hx0;
                smooth_hy0_ = sprite_layer->hy0;
                smooth_hw_  = sprite_layer->hw;
                smooth_hh_  = sprite_layer->hh;
                last_display_start_ = disp_start;
                has_uploaded_ = true;
                tex_stale_ = true;
            } else if (want_smooth && smooth_step->flip_seq == smooth_last_flip_seq_ &&
                       smooth_active_ && smooth_k_ < smooth_K_ && !vga.any_dirty_row()) {
                // Sub-pixel 60Hz interpolation frames k = 2..K (ZERO VGA scanout, ZERO VRAM upload!)
                // Automatically drops out to live tex_ if player stops (k==K) or dialogue/menu draws onto displayed page!
                ++smooth_k_;
            } else {
                smooth_active_ = false;
                const bool need_scan = full_redraw || vga.any_dirty_row();
                if (need_scan) {
                    orfd::recomp::render_vga_abgr32(vga, shadow_abgr_.data(), kGameW,
                                                    full_redraw ? nullptr : vga.dirty_rows_mask());
                }
                if (need_scan || tex_stale_) {
                    t = tex_[cur_];
                    blit_cpu_to_tex(t, stride_px_[cur_], shadow_abgr_.data(), kGameW, kGameH);
                    last_uploaded_idx_ = cur_;
                    last_display_start_ = disp_start;
                    has_uploaded_ = true;
                    tex_stale_ = false;
                    cur_ = (cur_ + 1) % kRingCount;
                } else {
                    t = tex_[last_uploaded_idx_];
                }
                // Keep clean Frame A primed while standing in ORFIELD so even step #1 glides smoothly!
                if (osd.smooth_scroll && layer_ok) {
                    if (need_scan || !has_prev_clean_bg_) {
                        uint32_t pal[256];
                        vga.fill_palette_abgr(pal);
                        build_clean_bg(shadow_abgr_, *sprite_layer, pal, prev_clean_bg_);
                        has_prev_clean_bg_ = true;
                    }
                } else {
                    has_prev_clean_bg_ = false;
                }
            }
        }

        // Incremental dirty-row CPU-RAM rasterization + triple-buffered dirty-span GPU blit (zero tearing, <0.2 ms!)
        if (osd.open && (osd.dirty || !has_osd_uploaded_) && osd_tex_[osd_cur_]) {
            uint32_t* dst = static_cast<uint32_t*>(vita2d_texture_get_datap(osd_tex_[osd_cur_]));
            osd_cache_.render_to_ring(dst, osd_stride_px_[osd_cur_], osd_cur_, osd);
            osd_last_idx_ = osd_cur_;
            osd_cur_ = (osd_cur_ + 1) % kRingCount;
            has_osd_uploaded_ = true;
            osd.dirty = false;
        }
        if (osd.show_fps && (fps_dirty_ || !has_fps_uploaded_) && fps_tex_[fps_cur_]) {
            orfd::osd::render_fps_badge(fps_buf_.data(), orfd::osd::kFpsW, measured_fps_);
            blit_cpu_to_tex(fps_tex_[fps_cur_], fps_stride_px_[fps_cur_], fps_buf_.data(),
                            orfd::osd::kFpsW, orfd::osd::kFpsH);
            fps_last_idx_ = fps_cur_;
            fps_cur_ = (fps_cur_ + 1) % kRingCount;
            has_fps_uploaded_ = true;
            fps_dirty_ = false;
        }

        float dst_w = 870.4f, dst_h = 544.0f;
        switch (osd.aspect_mode & 3) {
            case 0: dst_w = 870.4f; dst_h = 544.0f; break; // 16:10 宽屏 (640x400 -> 870x544)
            case 1: dst_w = 725.3f; dst_h = 544.0f; break; // 4:3 复古
            case 2: dst_w = 960.0f; dst_h = 544.0f; break; // 全屏拉伸
            default: dst_w = 640.0f; dst_h = 400.0f; break; // 1:1 点对点
        }
        const float x = (static_cast<float>(kScreenW) - dst_w) * 0.5f;
        const float y = (static_cast<float>(kScreenH) - dst_h) * 0.5f;
        const float sx = dst_w / static_cast<float>(kGameW);
        const float sy = dst_h / static_cast<float>(kGameH);

        vita2d_start_drawing();
        vita2d_clear_screen();
        if (smooth_active_ && osd.smooth_scroll &&
            pano_tex_[pano_last_idx_] != nullptr && hero_tex_[pano_last_idx_] != nullptr) {
            // Strict A -> B non-extrapolating 60Hz sub-pixel interpolation (0 rebound on stop!):
            // - Camera-Pan mode (smooth_hero_only_ == false): background & fg glide by +rem, hero stays locked
            // - Edge/Indoor Hero-Glide mode (smooth_hero_only_ == true): background & fg stay locked, hero glides by -rem!
            const float frac = static_cast<float>(smooth_k_) / static_cast<float>(std::max(1, smooth_K_));
            const float rem_x = (1.0f - frac) * static_cast<float>(smooth_dx_);
            const float rem_y = (1.0f - frac) * static_cast<float>(smooth_dy_);
            const float bg_off_x = smooth_hero_only_ ? 0.0f : rem_x;
            const float bg_off_y = smooth_hero_only_ ? 0.0f : rem_y;
            const float hero_off_x = smooth_hero_only_ ? -rem_x : 0.0f;
            const float hero_off_y = smooth_hero_only_ ? -rem_y : 0.0f;

            // Layer 1: Clean hero-free background (672x432 panorama)
            vita2d_draw_texture_part_scale(
                pano_tex_[pano_last_idx_], x, y,
                static_cast<float>(kPanoPad) - bg_off_x,
                static_cast<float>(kPanoPad) - bg_off_y,
                static_cast<float>(kGameW), static_cast<float>(kGameH), sx, sy);

            // Layer 2: Hero sprite (clipped cleanly to viewport [0,640)x[0,400))
            {
                float hdx = static_cast<float>(smooth_hx0_) + hero_off_x;
                float hdy = static_cast<float>(smooth_hy0_) + hero_off_y;
                float htx = 1.0f, hty = 1.0f;
                float htw = static_cast<float>(smooth_hw_);
                float hth = static_cast<float>(smooth_hh_);
                if (hdx < 0.0f) { htx -= hdx; htw += hdx; hdx = 0.0f; }
                if (hdy < 0.0f) { hty -= hdy; hth += hdy; hdy = 0.0f; }
                if (hdx + htw > static_cast<float>(kGameW)) htw = static_cast<float>(kGameW) - hdx;
                if (hdy + hth > static_cast<float>(kGameH)) hth = static_cast<float>(kGameH) - hdy;
                if (htw > 0.0f && hth > 0.0f) {
                    vita2d_draw_texture_part_scale(
                        hero_tex_[pano_last_idx_],
                        x + hdx * sx, y + hdy * sy,
                        htx, hty, htw, hth, sx, sy);
                }
            }

            // Layer 3: Foreground roofs / in-front NPCs locked to background (clipped to viewport!)
            if (smooth_has_fg_ && fg_tex_[pano_last_idx_] != nullptr) {
                float dx0 = static_cast<float>(smooth_fx0_) + bg_off_x;
                float dy0 = static_cast<float>(smooth_fy0_) + bg_off_y;
                float tx0 = 1.0f;
                float ty0 = 1.0f;
                float tw  = static_cast<float>(smooth_fw_);
                float th  = static_cast<float>(smooth_fh_);
                if (dx0 < 0.0f) { tx0 -= dx0; tw += dx0; dx0 = 0.0f; }
                if (dy0 < 0.0f) { ty0 -= dy0; th += dy0; dy0 = 0.0f; }
                if (dx0 + tw > static_cast<float>(kGameW)) tw = static_cast<float>(kGameW) - dx0;
                if (dy0 + th > static_cast<float>(kGameH)) th = static_cast<float>(kGameH) - dy0;
                if (tw > 0.0f && th > 0.0f) {
                    vita2d_draw_texture_part_scale(
                        fg_tex_[pano_last_idx_],
                        x + dx0 * sx, y + dy0 * sy,
                        tx0, ty0, tw, th, sx, sy);
                }
            }
        } else {
            vita2d_draw_texture_scale(t, x, y, sx, sy);
        }

        // Optional crisp FPS badge (top-left)
        if (osd.show_fps && has_fps_uploaded_ && fps_tex_[fps_last_idx_]) {
            vita2d_draw_texture(fps_tex_[fps_last_idx_], 12.0f, 10.0f);
        }

        // Optional toast pill (top-right, 1.5s auto-hide)
        if (toast_frames_ > 0 && toast_tex_[toast_last_idx_] && !osd.open) {
            vita2d_draw_texture(toast_tex_[toast_last_idx_],
                static_cast<float>(kScreenW - orfd::osd::kToastW - 14), 12.0f);
            --toast_frames_;
        }

        // Modern Chinese OSD Settings overlay (START to toggle)
        if (osd.open && has_osd_uploaded_ && osd_tex_[osd_last_idx_]) {
            vita2d_draw_rectangle(0.0f, 0.0f, static_cast<float>(kScreenW), static_cast<float>(kScreenH),
                                  RGBA8(4, 8, 18, 138));
            const float ox = (static_cast<float>(kScreenW) - static_cast<float>(orfd::osd::kOsdW)) * 0.5f;
            const float oy = (static_cast<float>(kScreenH) - static_cast<float>(orfd::osd::kOsdH)) * 0.5f;
            vita2d_draw_texture(osd_tex_[osd_last_idx_], ox, oy);
        }

        vita2d_end_drawing();
        vita2d_swap_buffers();

        // Keep real PS Vita awake during long cutscenes
        if ((++power_tick_cnt_ & 127u) == 0) {
            sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DISABLE_AUTO_SUSPEND);
        }

        // Let hardware VSync (vita2d_set_vblank_wait(1)) pace frames cleanly with ZERO
        // 59.94Hz vs 60.00Hz phase-beat stutter! Only engage the 16667 us software fallback
        // if swap_buffers returned unthrottled (<12ms, e.g. Vita3K with VSync disabled).
        constexpr uint64_t kFrameUs = 16667u;
        uint64_t now = static_cast<uint64_t>(sceKernelGetProcessTimeWide());
        const bool hw_vsync_paced = (last_present_us_ != 0 && now >= last_present_us_ + 12000u);
        if (hw_vsync_paced) {
            next_present_us_ = now + kFrameUs;
        } else if (next_present_us_ == 0 || now > next_present_us_ + kFrameUs * 2u) {
            next_present_us_ = now + kFrameUs;
        } else {
            if (now < next_present_us_) {
                const uint64_t rem = next_present_us_ - now;
                if (rem > 2200u && rem <= kFrameUs) {
                    sceKernelDelayThread(static_cast<uint32_t>(rem - 1600u));
                    now = static_cast<uint64_t>(sceKernelGetProcessTimeWide());
                }
                while (now < next_present_us_ && (next_present_us_ - now) <= 2500u) {
                    now = static_cast<uint64_t>(sceKernelGetProcessTimeWide());
                }
            }
            next_present_us_ += kFrameUs;
        }
        last_present_us_ = now;

        // Update FPS moving average every 0.5s
        ++fps_frame_cnt_;
        if (fps_window_start_us_ == 0) {
            fps_window_start_us_ = now;
        } else if (now - fps_window_start_us_ >= 500000u) {
            measured_fps_ = static_cast<float>(fps_frame_cnt_) * 1000000.0f /
                            static_cast<float>(now - fps_window_start_us_);
            fps_frame_cnt_ = 0;
            fps_window_start_us_ = now;
            fps_dirty_ = true;
        }
    }

private:
    static void blit_cpu_to_tex(vita2d_texture* t, int dst_stride_px,
                                const uint32_t* src, int w, int h) {
        uint32_t* dst = static_cast<uint32_t*>(vita2d_texture_get_datap(t));
        if (dst_stride_px == w) {
            std::memcpy(dst, src, static_cast<size_t>(w) * static_cast<size_t>(h) * sizeof(uint32_t));
        } else {
            for (int y = 0; y < h; ++y) {
                std::memcpy(dst + static_cast<size_t>(y) * dst_stride_px,
                            src + static_cast<size_t>(y) * w,
                            static_cast<size_t>(w) * sizeof(uint32_t));
            }
        }
    }

    static void blit_cpu_sub_to_tex(vita2d_texture* t, int dst_stride_px,
                                    const uint32_t* src, int sub_w, int sub_h) {
        uint32_t* dst = static_cast<uint32_t*>(vita2d_texture_get_datap(t));
        for (int y = 0; y < sub_h; ++y) {
            std::memcpy(dst + static_cast<size_t>(y) * dst_stride_px,
                        src + static_cast<size_t>(y) * sub_w,
                        static_cast<size_t>(sub_w) * sizeof(uint32_t));
        }
    }

    // Build hero-free background frame by restoring exact VGA pixels saved before hero sprite blit
    static void build_clean_bg(const std::vector<uint32_t>& raw_fb,
                               const orfd::recomp::Machine::OrfieldSpriteLayer& ly,
                               const uint32_t pal[256],
                               std::vector<uint32_t>& out_bg) {
        std::memcpy(out_bg.data(), raw_fb.data(), raw_fb.size() * sizeof(uint32_t));
        for (int y = 0; y < ly.hh; ++y) {
            const int dy = ly.hy0 + y;
            if (dy < 0 || dy >= kGameH) continue;
            uint32_t* dst = out_bg.data() + static_cast<size_t>(dy) * kGameW + ly.hx0;
            const uint8_t* mrow = ly.hero_mask.data() + static_cast<size_t>(y) * ly.hw;
            const uint8_t* urow = ly.under_hero_idx.data() + static_cast<size_t>(y) * ly.hw;
            for (int x = 0; x < ly.hw; ++x) {
                if (mrow[x]) dst[x] = pal[urow[x] & 15u];
            }
        }
    }

    // Rasterize masked sprite with 1px transparent padding + neighbor RGB bleed (zero bilinear dark halo!)
    static void rasterize_masked_sprite(const uint8_t* idx_buf, const uint8_t* mask_buf,
                                        int w, int h, const uint32_t pal[256], uint32_t* out) {
        const int pw = w + 2;
        const int ph = h + 2;
        std::memset(out, 0, static_cast<size_t>(pw) * static_cast<size_t>(ph) * sizeof(uint32_t));
        for (int y = 0; y < h; ++y) {
            uint32_t* drow = out + static_cast<size_t>(y + 1) * pw + 1;
            const uint8_t* irow = idx_buf + static_cast<size_t>(y) * w;
            const uint8_t* mrow = mask_buf + static_cast<size_t>(y) * w;
            for (int x = 0; x < w; ++x) {
                if (mrow[x]) {
                    drow[x] = pal[irow[x] & 15u] | 0xFF000000u;
                }
            }
        }
        // Dilate RGB (keeping alpha == 0) onto 4-connected transparent edge neighbors for clean bilinear filtering
        for (int y = 0; y < ph; ++y) {
            uint32_t* row = out + static_cast<size_t>(y) * pw;
            for (int x = 0; x < pw; ++x) {
                if ((row[x] & 0xFF000000u) != 0u) continue;
                uint32_t nb = 0u;
                if (x > 0 && (row[x - 1] & 0xFF000000u))           nb = row[x - 1];
                else if (x + 1 < pw && (row[x + 1] & 0xFF000000u)) nb = row[x + 1];
                else if (y > 0 && (out[(y - 1) * pw + x] & 0xFF000000u))      nb = out[(y - 1) * pw + x];
                else if (y + 1 < ph && (out[(y + 1) * pw + x] & 0xFF000000u)) nb = out[(y + 1) * pw + x];
                if (nb != 0u) row[x] = nb & 0x00FFFFFFu;
            }
        }
    }

    // Stitch 672x432 panorama (cur_bg center + prev_bg leaving edge + 1px bilinear clamp border)
    // Writes strictly write-only into CDRAM from cached CPU RAM (zero uncached CDRAM read-backs!).
    static void stitch_panorama_to_tex(vita2d_texture* t, int dst_stride,
                                       const uint32_t* prev_bg, const uint32_t* cur_bg,
                                       int dx, int dy) {
        uint32_t* dst = static_cast<uint32_t*>(vita2d_texture_get_datap(t));
        const int adx = std::clamp(dx, -kPanoPad, kPanoPad);
        const int ady = std::clamp(dy, -kPanoPad, kPanoPad);

        // Helper: write one panorama row y in [0..kPanoH-1] with 1px left/right edge clamping
        auto write_pano_row = [&](int py, const uint32_t* center_row, const uint32_t* edge_row) {
            uint32_t* drow = dst + static_cast<size_t>(py) * dst_stride;
            if (adx > 0 && edge_row != nullptr) {
                const int x0 = kPanoPad - adx;
                if (x0 > 0) drow[x0 - 1] = edge_row[0];
                std::memcpy(drow + x0, edge_row, static_cast<size_t>(adx) * sizeof(uint32_t));
                std::memcpy(drow + kPanoPad, center_row, static_cast<size_t>(kGameW) * sizeof(uint32_t));
                drow[kPanoPad + kGameW] = center_row[kGameW - 1];
            } else if (adx < 0 && edge_row != nullptr) {
                const int w = -adx;
                drow[kPanoPad - 1] = center_row[0];
                std::memcpy(drow + kPanoPad, center_row, static_cast<size_t>(kGameW) * sizeof(uint32_t));
                std::memcpy(drow + kPanoPad + kGameW, edge_row + (kGameW - w), static_cast<size_t>(w) * sizeof(uint32_t));
                if (kPanoPad + kGameW + w < kPanoW) {
                    drow[kPanoPad + kGameW + w] = edge_row[kGameW - 1];
                }
            } else {
                drow[kPanoPad - 1] = center_row[0];
                std::memcpy(drow + kPanoPad, center_row, static_cast<size_t>(kGameW) * sizeof(uint32_t));
                drow[kPanoPad + kGameW] = center_row[kGameW - 1];
            }
        };

        // Top leaving strip (scrolling Down: ady > 0) + 1px top clamp row
        if (ady > 0) {
            const int y0 = kPanoPad - ady;
            if (y0 > 0) write_pano_row(y0 - 1, prev_bg, nullptr);
            for (int y = 0; y < ady; ++y) {
                write_pano_row(y0 + y, prev_bg + static_cast<size_t>(y) * kGameW, nullptr);
            }
        } else {
            // 1px top clamp row above cur_bg row 0
            write_pano_row(kPanoPad - 1, cur_bg, prev_bg);
        }

        // Main 400 rows (cur_bg center + horizontal leaving strip if adx != 0)
        for (int y = 0; y < kGameH; ++y) {
            write_pano_row(kPanoPad + y,
                           cur_bg + static_cast<size_t>(y) * kGameW,
                           prev_bg + static_cast<size_t>(y) * kGameW);
        }

        // Bottom leaving strip (scrolling Up: ady < 0) + 1px bottom clamp row
        if (ady < 0) {
            const int h = -ady;
            for (int y = 0; y < h; ++y) {
                write_pano_row(kPanoPad + kGameH + y,
                               prev_bg + static_cast<size_t>(kGameH - h + y) * kGameW, nullptr);
            }
            if (kPanoPad + kGameH + h < kPanoH) {
                write_pano_row(kPanoPad + kGameH + h,
                               prev_bg + static_cast<size_t>(kGameH - 1) * kGameW, nullptr);
            }
        } else {
            // 1px bottom clamp row below cur_bg row 399
            write_pano_row(kPanoPad + kGameH,
                           cur_bg + static_cast<size_t>(kGameH - 1) * kGameW,
                           prev_bg + static_cast<size_t>(kGameH - 1) * kGameW);
        }
    }

    vita2d_texture* tex_[kRingCount]{nullptr, nullptr, nullptr};
    int stride_px_[kRingCount]{kGameW, kGameW, kGameW};
    vita2d_texture* pano_tex_[kRingCount]{nullptr, nullptr, nullptr};
    int pano_stride_px_[kRingCount]{kPanoW, kPanoW, kPanoW};
    vita2d_texture* hero_tex_[kRingCount]{nullptr, nullptr, nullptr};
    int hero_stride_px_[kRingCount]{kHeroMax, kHeroMax, kHeroMax};
    vita2d_texture* fg_tex_[kRingCount]{nullptr, nullptr, nullptr};
    int fg_stride_px_[kRingCount]{kFgMax, kFgMax, kFgMax};
    vita2d_texture* osd_tex_[kRingCount]{nullptr, nullptr, nullptr};
    int osd_stride_px_[kRingCount]{orfd::osd::kOsdW, orfd::osd::kOsdW, orfd::osd::kOsdW};
    vita2d_texture* toast_tex_[kRingCount]{nullptr, nullptr, nullptr};
    int toast_stride_px_[kRingCount]{orfd::osd::kToastW, orfd::osd::kToastW, orfd::osd::kToastW};
    vita2d_texture* fps_tex_[kRingCount]{nullptr, nullptr, nullptr};
    int fps_stride_px_[kRingCount]{orfd::osd::kFpsW, orfd::osd::kFpsW, orfd::osd::kFpsW};
    vita2d_texture* splash_tex_ = nullptr;
    int splash_stride_px_ = orfd::osd::kSplashW;
    orfd::osd::OsdCardCache osd_cache_;
    std::vector<uint32_t> shadow_abgr_;
    std::vector<uint32_t> prev_clean_bg_;
    std::vector<uint32_t> cur_clean_bg_;
    std::vector<uint32_t> hero_buf_;
    std::vector<uint32_t> fg_buf_;
    std::vector<uint32_t> toast_buf_;
    std::vector<uint32_t> fps_buf_;
    std::vector<uint32_t> splash_buf_;
    int cur_ = 0;
    int last_uploaded_idx_ = 0;
    int pano_cur_ = 0;
    int pano_last_idx_ = 0;
    bool has_prev_clean_bg_ = false;
    bool smooth_active_ = false;
    bool smooth_hero_only_ = false;
    bool tex_stale_ = false;
    uint64_t smooth_last_flip_seq_ = 0;
    int smooth_k_ = 0;
    int smooth_K_ = 1;
    int16_t smooth_dx_ = 0;
    int16_t smooth_dy_ = 0;
    int16_t smooth_hx0_ = 0, smooth_hy0_ = 0, smooth_hw_ = 0, smooth_hh_ = 0;
    int16_t smooth_fx0_ = 0, smooth_fy0_ = 0, smooth_fw_ = 0, smooth_fh_ = 0;
    bool smooth_has_fg_ = false;
    int osd_cur_ = 0;
    int osd_last_idx_ = 0;
    bool has_osd_uploaded_ = false;
    int toast_cur_ = 0;
    int toast_last_idx_ = 0;
    int fps_cur_ = 0;
    int fps_last_idx_ = 0;
    bool has_fps_uploaded_ = false;
    uint16_t last_display_start_ = 0xFFFFu;
    bool has_uploaded_ = false;
    bool linear_ = true;
    int toast_frames_ = 0;
    uint64_t next_present_us_ = 0;
    uint64_t last_present_us_ = 0;
    uint32_t power_tick_cnt_ = 0;
    uint64_t fps_window_start_us_ = 0;
    uint32_t fps_frame_cnt_ = 0;
    float measured_fps_ = 60.0f;
    bool fps_dirty_ = true;
};

} // namespace

int main() {
    // Request full standard 444 MHz Vita CPU clock (official SDK call, no overclock plugin)
    scePowerSetArmClockFrequency(444);
    scePowerSetBusClockFrequency(222);
    scePowerSetGpuClockFrequency(222);
    scePowerSetGpuXbarClockFrequency(166);

    SceUID pwr_cb = sceKernelCreateCallback("orfd_pwr_cb", 0, &power_resume_cb, nullptr);
    if (pwr_cb >= 0) {
        scePowerRegisterCallback(pwr_cb);
    }

    sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG);
    sceIoMkdir("ux0:data", 0777);
    sceIoMkdir("ux0:data/orfd", 0777);
    sceIoMkdir("ux0:data/orfd/saves", 0777);
    sceIoMkdir("ux0:data/orfd/states", 0777);

    std::FILE* log_file = std::fopen("ux0:data/orfd/recomp-vita.log", "ab");
    auto log_line = [&](const std::string& msg) {
        if (log_file) {
            std::fprintf(log_file, "%s\n", msg.c_str());
            std::fflush(log_file);
        }
    };
    log_line("=== ORFD Native Recomp (Chinese OSD + Declick Audio + Core1/2 Offload) boot ===");

    int rc = 1;
    try {
        VitaGpuDisplay gpu;
        if (!gpu.init()) {
            log_line("FATAL: vita2d GPU initialization failed");
            if (log_file) std::fclose(log_file);
            return sceKernelExitProcess(1);
        }
        gpu.draw_boot_splash("正在加载游戏资源...");
        log_line("GPU initialized OK (640x400 triple-buffered A8B8G8R8 + NEON + Chinese OSD)");

        std::string data_dir = "ux0:data/orfd";
        if (file_exists("app0:data/OR.DAT") || file_exists("app0:data/or.dat")) {
            data_dir = "app0:data";
        }
        const std::string save_dir = "ux0:data/orfd/saves";
        log_line("Data dir: " + data_dir + " | Save dir: " + save_dir);

        auto m = std::make_unique<orfd::recomp::Machine>();
        m->yield_interval = 4096;
        m->host.log = log_line;
        m->host.now_us = []() -> uint64_t {
            return static_cast<uint64_t>(sceKernelGetProcessTimeWide());
        };
        m->host.sleep_us = nullptr;
        m->host.get_rtc = [](uint8_t& h, uint8_t& min, uint8_t& s, uint8_t& cs) {
            SceDateTime dt{};
            if (sceRtcGetCurrentClockLocalTime(&dt) < 0) return false;
            h = static_cast<uint8_t>(dt.hour);
            min = static_cast<uint8_t>(dt.minute);
            s = static_cast<uint8_t>(dt.second);
            cs = static_cast<uint8_t>(dt.microsecond / 10000);
            return true;
        };
        m->host.get_date = [](uint16_t& yr, uint8_t& mo, uint8_t& da, uint8_t& wd) {
            SceDateTime dt{};
            if (sceRtcGetCurrentClockLocalTime(&dt) < 0) return false;
            yr = static_cast<uint16_t>(dt.year);
            mo = static_cast<uint8_t>(dt.month);
            da = static_cast<uint8_t>(dt.day);
            wd = static_cast<uint8_t>(sceRtcGetDayOfWeek(dt.year, dt.month, dt.day));
            return true;
        };

        constexpr const char* kSettingsPath = "ux0:data/orfd/settings.cfg";
        constexpr const char* kStateDir = "ux0:data/orfd/states";
        orfd::osd::OsdState osd{};
        const bool loaded_cfg = orfd::osd::load_osd_settings(kSettingsPath, osd);
        gpu.apply_filter(osd.linear_filter);
        orfd::recomp::g_orfd_walk_speed_mode = osd.walk_speed;
        orfd::recomp::g_orfd_smooth_scroll_enabled = osd.smooth_scroll;
        orfd::recomp::g_orfd_overworld_no_encounter = osd.no_encounter;
        m->dash_assist_enabled = osd.dash_assist;
        m->audio.set_bgm_volume(osd.bgm_vol);
        m->audio.set_sfx_volume(osd.sfx_vol);
        gpu.warm_osd(osd);
        if (loaded_cfg) {
            log_line("Loaded OSD settings from ux0:data/orfd/settings.cfg");
        }
        bool boot_skip_auto_resume = false;
        {
            SceCtrlData boot_pad{};
            if (sceCtrlPeekBufferPositive(0, &boot_pad, 1) > 0 &&
                (boot_pad.buttons & SCE_CTRL_LTRIGGER) && (boot_pad.buttons & SCE_CTRL_RTRIGGER)) {
                boot_skip_auto_resume = true;
                log_line("L+R held at cold boot: skipping instant save auto-resume");
            }
        }
        bool boot_restore_reenable = boot_skip_auto_resume;
        uint32_t prev_buttons = 0;
        uint32_t prev_stick_dir = 0;
        uint32_t last_ctrl_ts = 0;
        bool has_ctrl_ts = false;
        uint32_t osd_release_mask = 0;
        uint32_t square_pulse_cnt = 0;

        // Verified ORFD 32-bit Gold helpers (shared_state + 0xBAC, cap 9,999,999; syncs ORBTL cache 0x2B7E:0x9984)
        auto read_game_gold = [&]() -> uint32_t {
            const int mod = m->active_module ? m->active_module->module_id : -1;
            if (mod == 1) { // ORBTL live battle mirror at 0x2B7E:0x9984 (low) / 0x9986 (high)
                const uint32_t lo = m->mem_r16(0x2B7Eu, 0x9984u);
                const uint32_t hi = m->mem_r16(0x2B7Eu, 0x9986u);
                return lo | (hi << 16);
            }
            const uint8_t* p = m->shared_state() + 0xBAC;
            return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
                   (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
        };
        auto write_game_gold = [&](uint32_t val) {
            constexpr uint32_t kMaxGold = 9999999u; // Exact ORFIELD cap (0x0098967F)
            if (val > kMaxGold) val = kMaxGold;
            uint8_t* p = m->shared_state() + 0xBAC;
            p[0] = static_cast<uint8_t>(val & 0xFFu);
            p[1] = static_cast<uint8_t>((val >> 8) & 0xFFu);
            p[2] = static_cast<uint8_t>((val >> 16) & 0xFFu);
            p[3] = static_cast<uint8_t>((val >> 24) & 0xFFu);
            const int mod = m->active_module ? m->active_module->module_id : -1;
            if (mod == 1) {
                m->mem_w16(0x2B7Eu, 0x9984u, static_cast<uint16_t>(val & 0xFFFFu));
                m->mem_w16(0x2B7Eu, 0x9986u, static_cast<uint16_t>(val >> 16));
            }
        };

        // Detect active Overworld free-roam (ORFIELD map_id == 0, FMAP active, outside Camp Menu/Dialogues/Cutscenes)
        auto is_orfield_overworld_roam = [&]() -> bool {
            if (!m->active_module || m->active_module->module_id != 0) return false;
            const uint8_t* st = m->shared_state();
            if (st[0x0BB0] != 0 || st[0x0BB1] != 0) return false;
            if (m->mem_r16(0x2C06u, 0x0072u) != 1u) return false;
            const uint16_t cs = m->cpu.cs;
            if (cs == 0x1F05u || cs == 0x2AA3u) return true;
            if (cs == 0x1000u || cs == 0x1299u || cs == 0x135Bu) {
                uint16_t bp = m->cpu.bp();
                for (int depth = 0; depth < 2 && bp != 0 && bp < 0xFFFAu; ++depth) {
                    const uint16_t ret_cs = m->mem_r16(m->cpu.ss, static_cast<uint16_t>(bp + 4u));
                    if (ret_cs == 0x1F05u || ret_cs == 0x2AA3u) return true;
                    if (ret_cs == 0x142Au || ret_cs == 0x2196u || ret_cs == 0x1892u ||
                        ret_cs == 0x1C8Bu || ret_cs == 0x1D46u) return false;
                    const uint16_t next_bp = m->mem_r16(m->cpu.ss, bp);
                    if (next_bp <= bp) break;
                    bp = next_bp;
                }
            }
            return false;
        };

        // Chronological 16-entry hardware ring-buffer sampler (shared between gameplay & modal OSD)
        auto sample_pad = [&](uint32_t& out_b, uint32_t& out_edge,
                              uint32_t& out_stick_dir, uint32_t& out_stick_edge) {
            SceCtrlData pads[16]{};
            int n = sceCtrlPeekBufferPositive(0, pads, 16);
            if (n > 16) n = 16;

            auto stick_of = [](const SceCtrlData& p) -> uint32_t {
                uint32_t d = 0;
                if (p.ly < 64)  d |= SCE_CTRL_UP;
                if (p.ly > 192) d |= SCE_CTRL_DOWN;
                if (p.lx < 64)  d |= SCE_CTRL_LEFT;
                if (p.lx > 192) d |= SCE_CTRL_RIGHT;
                return d;
            };

            out_b = 0;
            out_edge = 0;
            out_stick_dir = 0;
            out_stick_edge = 0;
            if (n > 0) {
                std::sort(pads, pads + n, [](const SceCtrlData& a, const SceCtrlData& c) {
                    return static_cast<int32_t>(a.timeStamp - c.timeStamp) < 0;
                });
                bool saw_new_ts = false;
                for (int i = 0; i < n; ++i) {
                    if (!has_ctrl_ts || static_cast<int32_t>(pads[i].timeStamp - last_ctrl_ts) > 0) {
                        const uint32_t sb = pads[i].buttons;
                        const uint32_t sd = stick_of(pads[i]);
                        out_edge |= (sb & ~prev_buttons);
                        out_stick_edge |= (sd & ~prev_stick_dir);
                        prev_buttons = sb;
                        prev_stick_dir = sd;
                        last_ctrl_ts = pads[i].timeStamp;
                        has_ctrl_ts = true;
                        saw_new_ts = true;
                    }
                }
                if (!saw_new_ts) {
                    const uint32_t sb = pads[n - 1].buttons;
                    const uint32_t sd = stick_of(pads[n - 1]);
                    out_edge = sb & ~prev_buttons;
                    out_stick_edge = sd & ~prev_stick_dir;
                    prev_buttons = sb;
                    prev_stick_dir = sd;
                }
                out_b = prev_buttons;
                out_stick_dir = prev_stick_dir;
            } else {
                prev_buttons = 0;
                prev_stick_dir = 0;
            }
        };

        m->host.poll_input = [&](uint16_t& held, bool& quit) {
            sceKernelCheckCallback();
            if (boot_restore_reenable) {
                boot_restore_reenable = false;
                m->instant_save_enabled = osd.instant_save;
            }
            if (g_power_suspending.exchange(false)) {
                if (osd.instant_save && m->can_capture_instant_save_now()) {
                    log_line("Suspend/Low-battery event: requesting sync instant save");
                    m->request_instant_save(true);
                }
            }
            if (g_power_resumed.exchange(false)) {
                gpu.reset_clock();
                m->reset_pacing_clock();
            }

            uint32_t b = 0, edge = 0, stick_dir = 0, stick_edge = 0;
            sample_pad(b, edge, stick_dir, stick_edge);

            // Suppress buttons still held down while exiting OSD (prevents ○/START bleed into game menus!)
            if (osd_release_mask != 0u) {
                osd_release_mask &= b;
                b &= ~osd_release_mask;
                edge &= ~osd_release_mask;
            }

            // Emergency instant exit combo: L + R + START
            if ((b & SCE_CTRL_LTRIGGER) && (b & SCE_CTRL_RTRIGGER) && (b & SCE_CTRL_START)) {
                osd.open = false;
                log_line("Exit requested via L+R+START combo");
                quit = true;
                return;
            }

            // START opens dedicated 60 FPS modal Chinese OSD Settings Menu (unless L+R held):
            //   - Zero open delay (no blocking snapshot or deferred present)
            //   - Cleanly pauses gameplay behind the dimmed screen (zero wasted VGA work)
            //   - Triple-buffered incremental row updates + deferred single-flush settings.cfg (zero lag, zero tearing!)
            const bool start_toggle = (edge & SCE_CTRL_START) &&
                                      !((b & SCE_CTRL_LTRIGGER) && (b & SCE_CTRL_RTRIGGER));
            if (start_toggle) {
                const int mod = m->active_module ? m->active_module->module_id : -1;
                osd.in_gameplay = (mod >= 0 && mod <= 3);
                osd.current_gold = osd.in_gameplay ? read_game_gold() : 0u;
                osd.open = true;
                osd.dirty = true;
                m->clear_input_queue();
                m->play_wav_index(0x1Au);

                bool settings_dirty = false;
                bool suspend_in_osd = false;
                uint32_t rep_dir = 0;
                uint64_t rep_next_us = 0;
                constexpr uint64_t kRepInitialUs = 240000u; // 240 ms initial hold delay
                constexpr uint64_t kRepStepUs    =  60000u; //  60 ms smooth repeat (~16.7 Hz)

                while (osd.open) {
                    // Present immediately on frame 0 (frozen game texture + triple-buffered OSD)
                    gpu.present(m->vga, osd, /*freeze_game=*/true);

                    sceKernelCheckCallback();
                    if (g_power_resumed.exchange(false)) {
                        gpu.reset_clock();
                    }
                    if (g_power_suspending.exchange(false)) {
                        suspend_in_osd = true;
                        osd.open = false;
                        break;
                    }

                    uint32_t mb = 0, medge = 0, msd = 0, msedge = 0;
                    sample_pad(mb, medge, msd, msedge);

                    if ((mb & SCE_CTRL_LTRIGGER) && (mb & SCE_CTRL_RTRIGGER) && (mb & SCE_CTRL_START)) {
                        osd.open = false;
                        log_line("Exit requested via L+R+START combo");
                        quit = true;
                        break;
                    }
                    if ((medge & SCE_CTRL_START) || (medge & SCE_CTRL_CIRCLE)) {
                        osd.open = false;
                        m->play_wav_index(0x15u);
                        break;
                    }

                    // Smooth directional auto-repeat (Up/Down menu scroll + Left/Right volume sliders)
                    const uint32_t cur_dir = (mb | msd) &
                                             (SCE_CTRL_UP | SCE_CTRL_DOWN | SCE_CTRL_LEFT | SCE_CTRL_RIGHT);
                    uint32_t nav_edge = medge | msedge;
                    const uint64_t now_us = static_cast<uint64_t>(sceKernelGetProcessTimeWide());
                    if (nav_edge & (SCE_CTRL_UP | SCE_CTRL_DOWN | SCE_CTRL_LEFT | SCE_CTRL_RIGHT)) {
                        rep_dir = cur_dir;
                        rep_next_us = now_us + kRepInitialUs;
                    } else if (cur_dir != 0u && cur_dir == rep_dir) {
                        if (now_us >= rep_next_us) {
                            // Auto-repeat Up/Down anywhere; Left/Right only on volume sliders (rows 6 & 7)
                            const uint32_t allow_mask = (osd.cursor == 6 || osd.cursor == 7)
                                ? (SCE_CTRL_UP | SCE_CTRL_DOWN | SCE_CTRL_LEFT | SCE_CTRL_RIGHT)
                                : (SCE_CTRL_UP | SCE_CTRL_DOWN);
                            nav_edge |= (cur_dir & allow_mask);
                            rep_next_us = now_us + kRepStepUs;
                        }
                    } else {
                        rep_dir = cur_dir;
                        rep_next_us = now_us + kRepInitialUs;
                    }

                    if (nav_edge & SCE_CTRL_UP) {
                        osd.cursor = (osd.cursor + orfd::osd::kOsdRows - 1) % orfd::osd::kOsdRows;
                        osd.dirty = true;
                        m->play_wav_index(0x1Au);
                    }
                    if (nav_edge & SCE_CTRL_DOWN) {
                        osd.cursor = (osd.cursor + 1) % orfd::osd::kOsdRows;
                        osd.dirty = true;
                        m->play_wav_index(0x1Au);
                    }

                    const int dir = (nav_edge & SCE_CTRL_RIGHT) ? 1 : ((nav_edge & SCE_CTRL_LEFT) ? -1 : 0);
                    const bool confirm = (medge & SCE_CTRL_CROSS) != 0;
                    if (dir != 0 || confirm) {
                        switch (osd.cursor) {
                            case 0:
                                osd.aspect_mode = (osd.aspect_mode + (dir < 0 ? 3 : 1)) & 3;
                                m->play_wav_index(0x1Au);
                                settings_dirty = true;
                                osd.dirty = true;
                                break;
                            case 1:
                                osd.linear_filter = !osd.linear_filter;
                                gpu.apply_filter(osd.linear_filter);
                                m->play_wav_index(0x1Au);
                                settings_dirty = true;
                                osd.dirty = true;
                                break;
                            case 2:
                                osd.walk_speed = (osd.walk_speed + (dir < 0 ? 2 : 1)) % 3;
                                orfd::recomp::g_orfd_walk_speed_mode = osd.walk_speed;
                                m->play_wav_index(0x1Au);
                                settings_dirty = true;
                                osd.dirty = true;
                                break;
                            case 3:
                                osd.smooth_scroll = !osd.smooth_scroll;
                                orfd::recomp::g_orfd_smooth_scroll_enabled = osd.smooth_scroll;
                                if (!osd.smooth_scroll) {
                                    m->reset_smooth_scroll_state();
                                    gpu.invalidate_smooth_scroll();
                                }
                                m->play_wav_index(0x1Au);
                                settings_dirty = true;
                                osd.dirty = true;
                                break;
                            case 4:
                                osd.dash_assist = !osd.dash_assist;
                                m->dash_assist_enabled = osd.dash_assist;
                                m->play_wav_index(0x1Au);
                                settings_dirty = true;
                                osd.dirty = true;
                                break;
                            case 5:
                                osd.square_mode = (osd.square_mode + 1) & 1;
                                m->play_wav_index(0x1Au);
                                settings_dirty = true;
                                osd.dirty = true;
                                break;
                            case 6: {
                                const int next_vol = std::clamp(osd.bgm_vol + (dir ? dir * 10 : 10), 0, 100);
                                if (next_vol != osd.bgm_vol) {
                                    osd.bgm_vol = next_vol;
                                    m->audio.set_bgm_volume(osd.bgm_vol);
                                    m->play_wav_index(0x1Au);
                                    settings_dirty = true;
                                    osd.dirty = true;
                                }
                                break;
                            }
                            case 7: {
                                const int next_vol = std::clamp(osd.sfx_vol + (dir ? dir * 10 : 10), 0, 100);
                                if (next_vol != osd.sfx_vol) {
                                    osd.sfx_vol = next_vol;
                                    m->audio.set_sfx_volume(osd.sfx_vol);
                                    m->play_wav_index(0x1Au);
                                    settings_dirty = true;
                                    osd.dirty = true;
                                }
                                break;
                            }
                            case 8:
                                osd.show_fps = !osd.show_fps;
                                m->play_wav_index(0x1Au);
                                settings_dirty = true;
                                osd.dirty = true;
                                break;
                            case 9:
                                osd.instant_save = !osd.instant_save;
                                m->instant_save_enabled = osd.instant_save;
                                if (!osd.instant_save) {
                                    m->clear_instant_save_states();
                                }
                                m->play_wav_index(0x1Au);
                                settings_dirty = true;
                                osd.dirty = true;
                                break;
                            case 10:
                                osd.no_encounter = !osd.no_encounter;
                                orfd::recomp::g_orfd_overworld_no_encounter = osd.no_encounter;
                                m->play_wav_index(osd.no_encounter ? 0x1Au : 0x15u);
                                settings_dirty = true;
                                osd.dirty = true;
                                break;
                            case 11:
                                if (osd.in_gameplay) {
                                    if (dir != 0) {
                                        osd.gold_step_idx = (osd.gold_step_idx + (dir < 0 ? 3 : 1)) & 3;
                                        m->play_wav_index(0x1Au);
                                        settings_dirty = true;
                                        osd.dirty = true;
                                    } else if (confirm) {
                                        static constexpr uint32_t kAddAmt[4] = {1000u, 10000u, 100000u, 9999999u};
                                        const uint32_t cur = read_game_gold();
                                        const uint32_t add = kAddAmt[osd.gold_step_idx & 3];
                                        const uint32_t next = (osd.gold_step_idx == 3 || cur > 9999999u - add)
                                                                  ? 9999999u
                                                                  : (cur + add);
                                        write_game_gold(next);
                                        osd.current_gold = read_game_gold();
                                        m->play_wav_index(0x1Au);
                                        osd.dirty = true;
                                    }
                                } else {
                                    m->play_wav_index(0x15u);
                                }
                                break;
                            case 12:
                                if (confirm && osd.in_gameplay) {
                                    osd.open = false;
                                    log_line("Return to title requested from Chinese OSD menu");
                                    m->play_wav_index(0x1Au);
                                    m->request_return_to_title();
                                } else if (confirm) {
                                    m->play_wav_index(0x15u);
                                }
                                break;
                            case 13:
                                if (confirm) {
                                    osd.open = false;
                                    log_line("Exit requested from Chinese OSD menu");
                                    quit = true;
                                }
                                break;
                        }
                    }
                }

                // Single atomic settings flush on OSD close/exit (zero disk stalls while switching options!)
                if (settings_dirty) {
                    orfd::osd::save_osd_settings(kSettingsPath, osd);
                }
                m->clear_input_queue();
                osd_release_mask = prev_buttons;
                gpu.reset_clock();
                m->reset_pacing_clock();
                if (suspend_in_osd) {
                    if (osd.instant_save && m->can_capture_instant_save_now()) {
                        log_line("Suspend/Low-battery event (from OSD): requesting sync instant save");
                        m->request_instant_save(true);
                    }
                } else if (!quit && !m->return_to_title_requested && osd.in_gameplay && osd.instant_save) {
                    // Queue async Core-2 instant save on OSD close (keeps OSD open instantaneous!)
                    m->request_instant_save(false);
                }
                held = 0;
                return;
            }

            // In-game shortcuts:
            //   SELECT     : Cycle aspect ratio (unchanged) + Chinese toast
            //   L + △      : Toggle Linear / Sharp Point filter (unchanged) + Chinese toast
            const bool filter_hotkey = (b & SCE_CTRL_LTRIGGER) && (b & SCE_CTRL_TRIANGLE);
            if (edge & SCE_CTRL_SELECT) {
                osd.aspect_mode = (osd.aspect_mode + 1) & 3;
                osd.dirty = true;
                orfd::osd::save_osd_settings(kSettingsPath, osd);
                gpu.show_toast(std::string("画面比例: ") + orfd::osd::aspect_label_zh(osd.aspect_mode));
            }
            if ((b & SCE_CTRL_LTRIGGER) && (edge & SCE_CTRL_TRIANGLE)) {
                osd.linear_filter = !osd.linear_filter;
                osd.dirty = true;
                gpu.apply_filter(osd.linear_filter);
                orfd::osd::save_osd_settings(kSettingsPath, osd);
                gpu.show_toast(std::string("画面滤镜: ") + orfd::osd::filter_label_zh(osd.linear_filter));
            }

            // Remapped PS Vita controls across ALL 7 modules:
            //   × (Cross)    -> Confirm / Interact / Attack / Jump (kKeySpace)
            //   ○ (Circle)   -> Cancel / Back / Secondary (kKeyX)
            //   △ (Triangle) -> Camp Menu / Return (kKeyEsc, unchanged; L+△ = filter)
            //   □ (Square)   -> Mode 0: Dialogue/Battle 15Hz Fast-Forward (kKeyZ pulse, solid Z in SFIGHT/NEKORUN)
            //                   Mode 1: One-tap 2X Walk Speed toggle + Chinese toast
            //   START        -> Chinese OSD Settings Menu
            //   SELECT       -> Cycle Aspect Ratio (unchanged)
            //   L / R        -> L = Dash (kKeyLShift), R = Fast Confirm (kKeyEnter)
            using namespace orfd::recomp;
            held = 0;
            if ((b & SCE_CTRL_UP)    || (stick_dir & SCE_CTRL_UP))    held |= kKeyUp;
            if ((b & SCE_CTRL_DOWN)  || (stick_dir & SCE_CTRL_DOWN))  held |= kKeyDown;
            if ((b & SCE_CTRL_LEFT)  || (stick_dir & SCE_CTRL_LEFT))  held |= kKeyLeft;
            if ((b & SCE_CTRL_RIGHT) || (stick_dir & SCE_CTRL_RIGHT)) held |= kKeyRight;
            if (b & SCE_CTRL_CROSS)    held |= kKeySpace;  // × = 确定 / 互动
            if (b & SCE_CTRL_CIRCLE)   held |= kKeyX;      // ○ = 取消 / 返回
            if ((b & SCE_CTRL_TRIANGLE) && !filter_hotkey) held |= kKeyEsc; // △ = 营地菜单 / 返回 (保持不变)
            if (b & SCE_CTRL_RTRIGGER) held |= kKeyEnter;  // R = 快捷确认
            if ((b & SCE_CTRL_LTRIGGER) && !filter_hotkey) held |= kKeyLShift; // L = 冲刺

            // Forward ALL ring-buffer rising edges (including sub-16ms quick taps!) to Machine's tap FIFO
            uint16_t tap_edges = 0;
            if ((edge & SCE_CTRL_UP)    || (stick_edge & SCE_CTRL_UP))    tap_edges |= kKeyUp;
            if ((edge & SCE_CTRL_DOWN)  || (stick_edge & SCE_CTRL_DOWN))  tap_edges |= kKeyDown;
            if ((edge & SCE_CTRL_LEFT)  || (stick_edge & SCE_CTRL_LEFT))  tap_edges |= kKeyLeft;
            if ((edge & SCE_CTRL_RIGHT) || (stick_edge & SCE_CTRL_RIGHT)) tap_edges |= kKeyRight;
            if (edge & SCE_CTRL_CROSS)    tap_edges |= kKeySpace;
            if (edge & SCE_CTRL_CIRCLE)   tap_edges |= kKeyX;
            if ((edge & SCE_CTRL_TRIANGLE) && !(b & SCE_CTRL_LTRIGGER)) tap_edges |= kKeyEsc;
            if (edge & SCE_CTRL_RTRIGGER) tap_edges |= kKeyEnter;

            // Square button behavior:
            //   - On Overworld free-roam: quick-toggle Overworld No Random Encounters + Chinese toast
            //   - Elsewhere: OSD-configured mode (Mode 0 = 15Hz Dialogue/Battle fast-forward, solid Z in SFIGHT/NEKORUN;
            //                                     Mode 1 = One-tap 2X Walk Speed toggle)
            const int cur_mod = m->active_module ? m->active_module->module_id : -1;
            const bool is_action_minigame = (cur_mod == 2 || cur_mod == 3); // SFIGHT / NEKORUN
            if (is_orfield_overworld_roam()) {
                if (edge & SCE_CTRL_SQUARE) {
                    osd.no_encounter = !osd.no_encounter;
                    orfd::recomp::g_orfd_overworld_no_encounter = osd.no_encounter;
                    osd.dirty = true;
                    orfd::osd::save_osd_settings(kSettingsPath, osd);
                    m->play_wav_index(osd.no_encounter ? 0x1Au : 0x15u);
                    gpu.show_toast(std::string("大地图不遇敌: ") + (osd.no_encounter ? "开启" : "关闭"));
                }
                square_pulse_cnt = 0;
            } else if (osd.square_mode == 1 && !is_action_minigame) {
                if (edge & SCE_CTRL_SQUARE) {
                    osd.walk_speed = (osd.walk_speed == 0) ? 1 : 0;
                    orfd::recomp::g_orfd_walk_speed_mode = osd.walk_speed;
                    osd.dirty = true;
                    orfd::osd::save_osd_settings(kSettingsPath, osd);
                    gpu.show_toast(std::string("移动速度: ") + orfd::osd::walk_speed_label_zh(osd.walk_speed));
                }
            } else {
                if (edge & SCE_CTRL_SQUARE) {
                    tap_edges |= kKeyZ;
                }
                if (b & SCE_CTRL_SQUARE) {
                    if (is_action_minigame) {
                        held |= kKeyZ; // Solid Z attack/jump in SFIGHT & NEKORUN
                    } else {
                        // Smooth 15Hz auto-advance pulse (2 frames ON, 2 frames OFF) for RPG dialogue/battle fast-forward!
                        if ((square_pulse_cnt & 3u) < 2u) {
                            held |= kKeyZ;
                        }
                        ++square_pulse_cnt;
                    }
                } else {
                    square_pulse_cnt = 0;
                }
            }
            if (tap_edges != 0) {
                m->notify_input_edges(tap_edges);
            }
        };

        bool first_frame_logged = false;
        m->host.present_frame = [&](const orfd::recomp::VgaDevice& vga, uint64_t) {
            gpu.present(vga, osd, false, &m->smooth_scroll_step(), &m->page_sprite_layer(vga.display_start()));
            if (!first_frame_logged) {
                first_frame_logged = true;
                log_line("First frame presented OK");
            }
        };

        if (!m->init_environment(data_dir, save_dir)) {
            log_line("FATAL: init_environment failed (missing OR.DAT?)");
            gpu.shutdown();
            if (log_file) std::fclose(log_file);
            return sceKernelExitProcess(1);
        }

#ifdef ORFD_USE_CLEAN_OUTER_MODULES
        m->register_module(orfd::recomp::clean_opening::descriptor());
        m->register_module(orfd::recomp::clean_title::descriptor());
        m->register_module(orfd::recomp::clean_ending::descriptor());
#else
        m->register_module(orfd::recomp::mod_opening::descriptor());
        m->register_module(orfd::recomp::mod_ortitle::descriptor());
        m->register_module(orfd::recomp::mod_ending::descriptor());
#endif
        m->register_module(orfd::recomp::mod_orfield::descriptor());
        m->register_module(orfd::recomp::mod_orbtl::descriptor());
        m->register_module(orfd::recomp::mod_sfight::descriptor());
        m->register_module(orfd::recomp::mod_nekorun::descriptor());

        VitaAudioThread audio_thread(m->audio);
        if (audio_thread.start()) {
            log_line("Audio kernel thread started OK (Core 1, MAIN 48000 Hz stereo, 2048-grain triple-buffered, FIR+Cubic+RAM preload)");
        } else {
            log_line("WARNING: Audio kernel thread failed to start; continuing muted");
        }

        m->host.on_state_event = [&](const char* ev) {
            if (!ev) return;
            if (std::strcmp(ev, "restored") == 0) {
                gpu.show_toast("已从即时存档续玩");
            } else if (std::strcmp(ev, "fallback_title") == 0) {
                gpu.show_toast("已回退至标题画面");
            }
        };

        m->configure_instant_save(kStateDir, osd.instant_save && !boot_skip_auto_resume, 30);
        if (boot_skip_auto_resume) {
            gpu.show_toast("已跳过即时续玩");
        } else if (osd.instant_save && m->has_valid_instant_save()) {
            gpu.draw_boot_splash("正在恢复即时存档...");
        }

        // Start at Title (module 6), matching APPARE.EXE (or auto-resume latest Instant Save State)
        rc = m->run_game_loop(6);
        log_line("Main game loop returned rc=" + std::to_string(rc));
        orfd::osd::save_osd_settings(kSettingsPath, osd);
        const bool audio_clean = audio_thread.stop();
        log_line(audio_clean ? "Audio thread stopped OK" : "Audio thread wait timed out; continuing exit");
        gpu.shutdown();
        log_line("GPU shutdown OK");
        if (!audio_clean) {
            // Avoid tearing down AudioEngine while a stalled audio thread could still reference it;
            // sceKernelExitProcess will immediately reclaim all process threads and memory.
            (void)m.release();
        }
    } catch (const std::exception& e) {
        log_line(std::string("FATAL exception: ") + e.what());
        rc = 1;
    } catch (...) {
        log_line("FATAL unknown exception");
        rc = 1;
    }
    if (pwr_cb >= 0) {
        scePowerUnregisterCallback(pwr_cb);
        sceKernelDeleteCallback(pwr_cb);
    }
    log_line("Exited cleanly with rc=" + std::to_string(rc));
    if (log_file) std::fclose(log_file);
    return sceKernelExitProcess(rc);
}
