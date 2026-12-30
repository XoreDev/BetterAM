#include "avcf_overlap_hook.hpp"

#include "betteram/core/tap_transition_dsp.hpp"
#include "track_b_analyzer.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <limits>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace betteram::runtime {

namespace {

// Optional CoreFoundation type-check helpers for crash-proof CFBoolean/CFString inspection.
using CFTypeID = std::uintptr_t;
using CFGetTypeIDFn = CFTypeID (*)(const void* cf);
using CFBooleanGetTypeIDFn = CFTypeID (*)();
using CFEqualFn = std::uint8_t (*)(const void* cf1, const void* cf2);

constexpr std::uint32_t kCFStringEncodingUTF8 = 0x08000100u;

template <typename Fn>
[[nodiscard]] Fn resolve_proc(HMODULE mod, const char* name) noexcept {
    if (!mod || !name) return nullptr;
    FARPROC proc = GetProcAddress(mod, name);
    if (!proc) return nullptr;
    return reinterpret_cast<Fn>(proc);
}

template <typename DataPtr>
[[nodiscard]] DataPtr resolve_data(HMODULE mod, const char* name) noexcept {
    if (!mod || !name) return nullptr;
    FARPROC proc = GetProcAddress(mod, name);
    if (!proc) return nullptr;
    return reinterpret_cast<DataPtr>(proc);
}

[[nodiscard]] std::filesystem::path resolve_default_data_root() {
    wchar_t buf[MAX_PATH]{};
    const DWORD len = GetEnvironmentVariableW(L"USERPROFILE", buf, MAX_PATH);
    if (len > 0 && len < MAX_PATH) {
        return std::filesystem::path(buf) / L".betteram";
    }
    return std::filesystem::current_path() / L".betteram";
}

// Non-blocking background log writer so IAT hooks on Apple Music's playback/queue
// threads never stall on synchronous file I/O.
class AsyncProbeLogger {
public:
    void start(const std::filesystem::path& log_path) {
        stop();
        std::error_code ec;
        if (log_path.has_parent_path()) {
            std::filesystem::create_directories(log_path.parent_path(), ec);
        }
        {
            std::scoped_lock lk(mu_);
            log_path_ = log_path;
            stopping_ = false;
            pending_.clear();
        }
        worker_ = std::thread([this]() { run(); });
    }

    void stop() {
        {
            std::scoped_lock lk(mu_);
            if (!worker_.joinable()) {
                stopping_ = true;
                return;
            }
            stopping_ = true;
        }
        cv_.notify_one();
        if (worker_.joinable()) {
            worker_.join();
        }
    }

    void enqueue(const std::string& msg) {
        std::ostringstream oss;
        oss << "[" << GetTickCount64() << "ms tid=" << GetCurrentThreadId() << "] " << msg << "\n";
        std::string line = oss.str();

        bool wake = false;
        {
            std::scoped_lock lk(mu_);
            if (stopping_) return;
            constexpr std::size_t kMaxQueuedLines = 4096u;
            if (pending_.size() >= kMaxQueuedLines) {
                return;
            }
            wake = pending_.empty();
            pending_.push_back(std::move(line));
        }
        if (wake) {
            cv_.notify_one();
        }
    }

private:
    void run() {
        std::filesystem::path path_copy;
        {
            std::scoped_lock lk(mu_);
            path_copy = log_path_;
        }
        std::ofstream ofs(path_copy, std::ios::app);
        std::vector<std::string> batch;
        batch.reserve(64);

        while (true) {
            {
                std::unique_lock lk(mu_);
                cv_.wait(lk, [this]() { return stopping_ || !pending_.empty(); });
                if (pending_.empty() && stopping_) {
                    break;
                }
                batch.swap(pending_);
            }
            if (!ofs.is_open()) {
                ofs.open(path_copy, std::ios::app);
            }
            if (ofs.is_open()) {
                for (const auto& line : batch) {
                    ofs << line;
                }
                ofs.flush();
            }
            batch.clear();
        }
    }

    std::mutex mu_;
    std::condition_variable cv_;
    std::filesystem::path log_path_;
    std::vector<std::string> pending_;
    bool stopping_{true};
    std::thread worker_;
};

struct PatchedIatSlot {
    void** slot{nullptr};
    void* original{nullptr};
    const char* name{nullptr};
};

struct GlobalAvcfState {
    std::mutex lifecycle_mu;
    AvcfResolvedSymbols syms{};
    CFGetTypeIDFn cf_get_type_id{nullptr};
    CFBooleanGetTypeIDFn cf_boolean_get_type_id{nullptr};
    CFEqualFn cf_equal{nullptr};

    AsyncProbeLogger logger;
    std::vector<PatchedIatSlot> patched_slots;

    std::atomic<bool> hook_active{false};
    std::atomic<bool> force_overlap_option{false};
    std::atomic<bool> has_queue_player{false};
    std::atomic<bool> apple_called_set_audio_tap{false};
    std::atomic<bool> supports_overlap_option_seen{false};
    std::atomic<std::uint32_t> patched_iat_count{0};
    std::atomic<std::uint32_t> queue_depth{0};
    std::atomic<double> last_item_duration_sec{0.0};
    std::atomic<double> last_item_current_sec{0.0};
    std::atomic<double> last_advance_time_sec{0.0};
    std::atomic<float> last_player_rate{0.0f};
    std::atomic<float> last_player_volume{-1.0f};
    std::atomic<bool> has_seen_player_volume{false};
    std::atomic<bool> volume_reassert_pending{false};
    std::atomic<std::uint64_t> last_volume_enforced_tick_ms{0u};
    std::atomic<std::uint64_t> hook_event_count{0};

    // Dual-Point Silent-Start Oracle telemetry (Point A = CoreMedia AudioTap, lock-free!)
    std::atomic<std::uint64_t> lead_item_gen{0u};
    std::atomic<std::uint64_t> lead_item_insert_tick_ms{0u};
    std::atomic<bool> lead_item_ever_audible{true};
    std::atomic<std::uint64_t> lead_tap_prepare_tick_ms{0u};
    std::atomic<std::uint64_t> lead_tap_first_process_tick_ms{0u};
    std::atomic<std::uint64_t> lead_tap_last_audible_tick_ms{0u};
    std::atomic<float> lead_tap_last_peak{0.0f};

    // Native FigPlayerOverlap progress tracking & lifetime protection
    // (updated on worker/playback threads, never on the WASAPI audio thread).
    std::mutex overlap_state_mu;
    void* retained_queue_player{nullptr};     // CFRetain'd active AVCFQueuePlayerRef (prevents UAF across player recreate!)
    void* apple_default_tap{nullptr};         // CFRetain'd Apple ITMTAudioProcessingTap (restored to itemB post-overlap)
    void* retained_scheduled_item_a{nullptr}; // CFRetain'd while overlap is scheduled
    void* retained_active_item_a{nullptr};    // CFRetain'd through entire active overlap
    void* retained_active_item_b{nullptr};    // CFRetain'd while our fade-in tap is attached to itemB
    void* active_tap_a{nullptr};              // CFRetain'd isolated fade-out MTAudioProcessingTap on itemA
    void* active_tap_b{nullptr};              // CFRetain'd isolated fade-in MTAudioProcessingTap on itemB
    void* scheduled_locked_item_a{nullptr};   // Locked once advanceTime scheduled on itemA (valid while retained)
    bool overlap_taps_attached_scheduled{false};
    bool overlap_taps_attached_active{false};
    bool deferred_tap_clear_scheduled{false}; // Deferred SetAudioTapProcessor(itemA, nullptr)
    bool deferred_tap_clear_active{false};
    std::atomic<void*> scheduled_item_a{nullptr};
    std::atomic<double> scheduled_adv_ts_sec{0.0};
    std::atomic<double> scheduled_blend_sec{0.0};
    std::atomic<double> scheduled_cue_in_sec{0.0};
    // Just-In-Time (JIT) overlap plan: keeps advanceTimeForOverlappedPlayback == kCMTimeInvalid
    // for 99% of normal playback (eliminating FigPlayerOverlap's pre-armed 2.5 ms WMF sinc-impulse
    // glitch AND mid-song Shuffle WASAPI Stop/Initialize/Start teardowns!), arming CoreMedia ONLY
    // ~0.18s before the actual outro blend begins when itemB is prepared (or 1.40s if still loading).
    std::atomic<bool> pending_jit_active{false};
    std::atomic<double> pending_jit_overlap_sec{0.0};
    std::atomic<double> pending_jit_cue_in_sec{0.0};
    std::atomic<void*> last_logged_jit_item{nullptr};
    std::atomic<double> last_logged_jit_overlap_sec{0.0};
    std::atomic<std::uint64_t> active_overlap_start_tick_ms{0};
    std::atomic<std::uint64_t> active_overlap_duration_ms{0};
    std::atomic<std::uint64_t> active_overlap_last_diag_tick_ms{0};
    std::atomic<bool> active_overlap_seek_cancelled{false};
    std::atomic<double> active_overlap_last_b_cur_sec{-1.0};
    std::atomic<std::uint64_t> active_overlap_last_b_tick_ms{0};
    // Active pre-arm de-glitch window [t_arm .. t_adv + 1.25s] + isolated tap flag for WASAPI hook.
    std::atomic<std::uint64_t> prearm_window_until_tick_ms{0};
    std::atomic<bool> isolated_taps_handling_overlap{false};
    std::atomic<int> last_multichannel_strategy{-1}; // -1=unset, 0=MatchDevice, 1=PreferStereo
    AvcfTapTransitionParams transition_params{};

    // Original IAT targets stored atomically so concurrent in-flight calls during
    // install/uninstall always dispatch cleanly without racing or calling nullptr.
    std::atomic<void*> orig_queue_player_create{nullptr};
    std::atomic<void*> orig_queue_player_insert_item{nullptr};
    std::atomic<void*> orig_queue_player_remove_item{nullptr};
    std::atomic<void*> orig_queue_player_remove_all_items{nullptr};
    std::atomic<void*> orig_queue_player_advance_to_next{nullptr};
    std::atomic<void*> orig_item_set_audio_tap{nullptr};
    std::atomic<void*> orig_item_set_forward_end_time{nullptr};
    std::atomic<void*> orig_player_set_rate{nullptr};
    std::atomic<void*> orig_player_set_volume{nullptr};
};

// Lazy immortal singleton: avoids AsyncProbeLogger::worker_ join under the Windows loader
// lock during ExitProcess(DLL_PROCESS_DETACH), preventing AMPLibraryAgent 0xc0000409 crashes.
GlobalAvcfState& get_global_avcf_state() {
    static GlobalAvcfState* instance = new GlobalAvcfState();
    return *instance;
}
#define g_avcf (get_global_avcf_state())

struct CfGuard {
    void* ptr{nullptr};
    explicit CfGuard(void* p = nullptr) noexcept : ptr(p) {}
    ~CfGuard() noexcept {
        if (ptr && g_avcf.syms.cf_release) {
            g_avcf.syms.cf_release(ptr);
        }
    }
    CfGuard(const CfGuard&) = delete;
    CfGuard& operator=(const CfGuard&) = delete;
    explicit operator bool() const noexcept { return ptr != nullptr; }
};

void set_retained_queue_player(void* player) noexcept {
    void* retained_new = nullptr;
    if (player && g_avcf.syms.cf_retain) {
        retained_new = const_cast<void*>(g_avcf.syms.cf_retain(player));
    }
    void* old_player = nullptr;
    void* redundant_new = nullptr;
    {
        std::scoped_lock lk(g_avcf.overlap_state_mu);
        if (g_avcf.retained_queue_player == player && player != nullptr) {
            redundant_new = retained_new;
        } else {
            old_player = g_avcf.retained_queue_player;
            g_avcf.retained_queue_player = retained_new;
            g_avcf.last_multichannel_strategy.store(-1, std::memory_order_relaxed);
        }
        g_avcf.has_queue_player.store(g_avcf.retained_queue_player != nullptr, std::memory_order_release);
    }
    if (redundant_new && g_avcf.syms.cf_release) {
        g_avcf.syms.cf_release(redundant_new);
    }
    if (old_player && g_avcf.syms.cf_release) {
        g_avcf.syms.cf_release(old_player);
    }
}

void adopt_queue_player_if_null(void* player) noexcept {
    if (!player || !g_avcf.syms.cf_retain) return;
    if (g_avcf.has_queue_player.load(std::memory_order_acquire)) return;
    void* retained_new = const_cast<void*>(g_avcf.syms.cf_retain(player));
    void* redundant_new = nullptr;
    {
        std::scoped_lock lk(g_avcf.overlap_state_mu);
        if (g_avcf.retained_queue_player == nullptr) {
            g_avcf.retained_queue_player = retained_new;
            g_avcf.has_queue_player.store(true, std::memory_order_release);
        } else {
            redundant_new = retained_new;
        }
    }
    if (redundant_new && g_avcf.syms.cf_release) {
        g_avcf.syms.cf_release(redundant_new);
    }
}

void clear_retained_queue_player_if_matches(void* player) noexcept {
    if (!player) return;
    void* old_player = nullptr;
    {
        std::scoped_lock lk(g_avcf.overlap_state_mu);
        if (g_avcf.retained_queue_player == player) {
            old_player = g_avcf.retained_queue_player;
            g_avcf.retained_queue_player = nullptr;
            g_avcf.has_queue_player.store(false, std::memory_order_release);
        }
    }
    if (old_player && g_avcf.syms.cf_release) {
        g_avcf.syms.cf_release(old_player);
    }
}

[[nodiscard]] void* copy_active_queue_player_retained() noexcept {
    if (!g_avcf.syms.cf_retain || !g_avcf.syms.cf_release) {
        return nullptr;
    }
    std::scoped_lock lk(g_avcf.overlap_state_mu);
    if (!g_avcf.retained_queue_player) {
        return nullptr;
    }
    return const_cast<void*>(g_avcf.syms.cf_retain(g_avcf.retained_queue_player));
}

[[nodiscard]] CMTime make_cmtime_seconds(double seconds, std::int32_t timescale = 600) noexcept {
    if (g_avcf.syms.cmtime_make_with_seconds) {
        return g_avcf.syms.cmtime_make_with_seconds(seconds, timescale);
    }
    CMTime out{};
    if (!std::isfinite(seconds) || timescale <= 0) {
        return out;
    }
    out.value = static_cast<std::int64_t>(std::llround(seconds * static_cast<double>(timescale)));
    out.timescale = timescale;
    out.flags = kCMTimeFlags_Valid;
    out.epoch = 0;
    return out;
}

[[nodiscard]] double cmtime_to_seconds(CMTime t) noexcept {
    if (g_avcf.syms.cmtime_get_seconds) {
        return g_avcf.syms.cmtime_get_seconds(t);
    }
    if (!cmtime_is_numeric(t)) {
        return std::numeric_limits<double>::quiet_NaN();
    }
    return static_cast<double>(t.value) / static_cast<double>(t.timescale);
}

[[nodiscard]] std::string format_cmtime(CMTime t) {
    std::ostringstream oss;
    if (!cmtime_is_valid(t)) {
        oss << "INVALID(flg=0x" << std::hex << t.flags << std::dec << ")";
        return oss.str();
    }
    if ((t.flags & kCMTimeFlags_Indefinite) != 0u) {
        oss << "INDEF(flg=0x" << std::hex << t.flags << std::dec << ")";
        return oss.str();
    }
    if ((t.flags & kCMTimeFlags_PositiveInfinity) != 0u) {
        oss << "+INF(flg=0x" << std::hex << t.flags << std::dec << ")";
        return oss.str();
    }
    if ((t.flags & kCMTimeFlags_NegativeInfinity) != 0u) {
        oss << "-INF(flg=0x" << std::hex << t.flags << std::dec << ")";
        return oss.str();
    }
    const double sec = cmtime_to_seconds(t);
    oss << std::fixed << std::setprecision(3) << sec << "s"
        << "(val=" << t.value << ",ts=" << t.timescale << ",flg=0x" << std::hex << t.flags << std::dec << ")";
    return oss.str();
}

[[nodiscard]] std::string format_ptr(const void* p) {
    std::ostringstream oss;
    oss << "0x" << std::hex << reinterpret_cast<std::uintptr_t>(p);
    return oss.str();
}

[[nodiscard]] std::string cfstring_to_utf8(const void* cf_str) {
    if (!cf_str || !g_avcf.cf_get_type_id || !g_avcf.syms.cf_string_get_type_id ||
        !g_avcf.syms.cf_string_get_cstring) {
        return {};
    }
    if (g_avcf.cf_get_type_id(cf_str) != g_avcf.syms.cf_string_get_type_id()) {
        return {};
    }
    char buf[512]{};
    if (g_avcf.syms.cf_string_get_cstring(cf_str, buf, static_cast<std::intptr_t>(sizeof(buf)), kCFStringEncodingUTF8) == 0u) {
        return {};
    }
    buf[sizeof(buf) - 1] = '\0';
    return std::string(buf);
}

[[nodiscard]] bool cfnumber_to_double(const void* cf_num, double& out) noexcept {
    if (!cf_num || !g_avcf.cf_get_type_id || !g_avcf.syms.cf_number_get_type_id ||
        !g_avcf.syms.cf_number_get_value) {
        return false;
    }
    if (g_avcf.cf_get_type_id(cf_num) != g_avcf.syms.cf_number_get_type_id()) {
        return false;
    }
    constexpr std::intptr_t kCFNumberFloat64Type = 6;
    double val = 0.0;
    if (g_avcf.syms.cf_number_get_value(cf_num, kCFNumberFloat64Type, &val) != 0u && std::isfinite(val)) {
        out = val;
        return true;
    }
    return false;
}

[[nodiscard]] bool cfnumber_to_int64(const void* cf_num, std::int64_t& out) noexcept {
    if (!cf_num || !g_avcf.cf_get_type_id || !g_avcf.syms.cf_number_get_type_id ||
        !g_avcf.syms.cf_number_get_value) {
        return false;
    }
    if (g_avcf.cf_get_type_id(cf_num) != g_avcf.syms.cf_number_get_type_id()) {
        return false;
    }
    constexpr std::intptr_t kCFNumberSInt64Type = 4;
    std::int64_t val = 0;
    if (g_avcf.syms.cf_number_get_value(cf_num, kCFNumberSInt64Type, &val) != 0u) {
        out = val;
        return true;
    }
    return false;
}

[[nodiscard]] std::string fourcc_to_string(std::uint32_t code) {
    char s[5]{
        static_cast<char>((code >> 24u) & 0xFFu),
        static_cast<char>((code >> 16u) & 0xFFu),
        static_cast<char>((code >> 8u) & 0xFFu),
        static_cast<char>(code & 0xFFu),
        '\0',
    };
    return std::string(s, 4);
}

[[nodiscard]] std::string cfurl_to_local_file_path(const void* cf_url) {
    if (!cf_url || !g_avcf.syms.cf_url_get_string) return {};
    // CFURLGetString follows the Get Rule: do NOT CFRelease url_str!
    const void* url_str = g_avcf.syms.cf_url_get_string(cf_url);
    if (!url_str) return {};
    std::string raw = cfstring_to_utf8(url_str);
    if (raw.empty()) return {};

    // Accept file:///C:/... or file://localhost/C:/...
    std::string path_part;
    if (raw.rfind("file://localhost/", 0) == 0) {
        path_part = raw.substr(17);
    } else if (raw.rfind("file:///", 0) == 0) {
        path_part = raw.substr(8);
    } else {
        return {};
    }

    // Percent-decode UTF-8 bytes
    std::string decoded;
    decoded.reserve(path_part.size());
    auto hex_nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (std::size_t i = 0; i < path_part.size(); ++i) {
        if (path_part[i] == '%' && i + 2 < path_part.size()) {
            const int hi = hex_nibble(path_part[i + 1]);
            const int lo = hex_nibble(path_part[i + 2]);
            if (hi >= 0 && lo >= 0) {
                decoded.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        decoded.push_back(path_part[i] == '/' ? '\\' : path_part[i]);
    }
    return decoded;
}

[[nodiscard]] std::string describe_cfdict_keys(const void* dict) {
    if (!dict || !g_avcf.syms.cf_dict_get_count || !g_avcf.syms.cf_dict_get_keys_and_values) {
        return "[]";
    }
    const std::intptr_t count = g_avcf.syms.cf_dict_get_count(dict);
    if (count <= 0) return "[]";
    constexpr std::size_t kMaxInspect = 32u;
    if (static_cast<std::size_t>(count) > kMaxInspect) {
        return "[count=" + std::to_string(count) + "]";
    }
    std::array<const void*, kMaxInspect> keys{};
    std::array<const void*, kMaxInspect> vals{};
    g_avcf.syms.cf_dict_get_keys_and_values(dict, keys.data(), vals.data());
    std::ostringstream oss;
    oss << "[";
    for (std::intptr_t i = 0; i < count; ++i) {
        if (i > 0) oss << ", ";
        const std::string ks = cfstring_to_utf8(keys[static_cast<std::size_t>(i)]);
        oss << (ks.empty() ? format_ptr(keys[static_cast<std::size_t>(i)]) : ks);
    }
    oss << "]";
    return oss.str();
}

[[nodiscard]] std::uint32_t query_queue_depth(void* player) noexcept {
    if (!player || !g_avcf.syms.queue_player_copy_current_items ||
        !g_avcf.syms.cf_array_get_count || !g_avcf.syms.cf_release) {
        return 0u;
    }
    void* items = g_avcf.syms.queue_player_copy_current_items(player);
    if (!items) return 0u;
    const std::intptr_t count = g_avcf.syms.cf_array_get_count(items);
    g_avcf.syms.cf_release(items);
    if (count <= 0) return 0u;
    return static_cast<std::uint32_t>(std::min<std::intptr_t>(count, 10000));
}

[[nodiscard]] void* copy_current_item_retained(void* player) noexcept {
    if (!player || !g_avcf.syms.player_copy_current_item || !g_avcf.syms.cf_release) {
        return nullptr;
    }
    return g_avcf.syms.player_copy_current_item(player);
}

// Queries AVCFPlayerCanOverlapPlaybackBetweenPlayerItems(player, item[0], item[1]) safely.
// Returns -1 if unavailable or queue_depth < 2, 0 if false, 1 if true.
[[nodiscard]] int query_can_overlap_pair(void* player) noexcept {
    const auto& s = g_avcf.syms;
    if (!player || !s.player_can_overlap_between_items || !s.queue_player_copy_current_items ||
        !s.cf_array_get_count || !s.cf_array_get_value_at_index || !s.cf_release) {
        return -1;
    }
    void* items = s.queue_player_copy_current_items(player);
    if (!items) return -1;
    int result = -1;
    if (s.cf_array_get_count(items) >= 2) {
        void* item_a = const_cast<void*>(s.cf_array_get_value_at_index(items, 0));
        void* item_b = const_cast<void*>(s.cf_array_get_value_at_index(items, 1));
        if (item_a && item_b) {
            result = (s.player_can_overlap_between_items(player, item_a, item_b) != 0u) ? 1 : 0;
        }
    }
    s.cf_release(items);
    return result;
}

[[nodiscard]] int query_supports_overlap(void* player) noexcept {
    if (!player || !g_avcf.syms.player_get_supports_advance_time) return -1;
    return (g_avcf.syms.player_get_supports_advance_time(player) != 0u) ? 1 : 0;
}

// ============================================================================
// Isolated Per-Item Native MTAudioProcessingTap Crossfade Engine
// ============================================================================
// Empirically proven on Apple Music for Windows (FigWMFAudioRenderPipeline):
//  1. Windows WMF backend does NOT apply AVCFPlayerItemSetAudioMix (AudioCurves)
//     ramps (0 wmf*Curve* symbols in CoreMedia.dll; AMPLibraryAgent doesn't even
//     import AVCFPlayerItemSetAudioMix), and attaching AudioMix mid-song degrades
//     normal playback without fading itemA.
//  2. Apple Music attaches ONE shared ITMTAudioProcessingTap to every item; leaving
//     it on both itemA and itemB concurrently during overlap corrupts shared state.
//  3. Instead, during normal playback we touch NOTHING (100% bit-exact stock Apple
//     Music). Only for the active overlap window, we attach a dedicated, lock-free,
//     per-item MTAudioProcessingTap to itemA (equal-power cosine fade-out 1->0 +
//     gentle 165 Hz DJ bass-swap high-pass) and a separate isolated tap to itemB
//     (complementary equal-power sine fade-in 0->1), then restore Apple's original
//     tap onto itemB when overlap finishes!

struct CoreAudioASBD {
    double mSampleRate{48000.0};
    std::uint32_t mFormatID{0};         // 'lpcm' = 0x6C70636Du
    std::uint32_t mFormatFlags{0};      // bit0=Float(1), bit5=NonInterleaved(32)
    std::uint32_t mBytesPerPacket{0};
    std::uint32_t mFramesPerPacket{0};
    std::uint32_t mBytesPerFrame{0};
    std::uint32_t mChannelsPerFrame{0};
    std::uint32_t mBitsPerChannel{0};
    std::uint32_t mReserved{0};
};
static_assert(sizeof(CoreAudioASBD) == 40, "CoreAudioASBD must be 40 bytes on x64");

struct CoreAudioBuffer {
    std::uint32_t mNumberChannels{0};
    std::uint32_t mDataByteSize{0};
    void* mData{nullptr};
};
static_assert(sizeof(CoreAudioBuffer) == 16, "CoreAudioBuffer must be 16 bytes on x64");

struct CoreAudioBufferList {
    std::uint32_t mNumberBuffers{0};
    CoreAudioBuffer mBuffers[1]; // offset +0x08 on 64-bit Windows
};

#pragma pack(push, 4)
// Exact ABI verified in CoreMedia.dll!MTAudioProcessingTapCreate (0x18078E500):
// version(+0x00, 4B), clientInfo(+0x04, 8B), init(+0x0C), finalize(+0x14),
// prepare(+0x1C), unprepare(+0x24), process(+0x2C); total = 52 (0x34) bytes!
struct CoreMediaAudioTapCallbacks {
    std::int32_t version{0};
    void* clientInfo{nullptr};
    void (*init)(void* tap, void* client_info, void** storage_out){nullptr};
    void (*finalize)(void* tap){nullptr};
    void (*prepare)(void* tap, std::int64_t max_frames, const CoreAudioASBD* processing_format){nullptr};
    void (*unprepare)(void* tap){nullptr};
    void (*process)(
        void* tap,
        std::int64_t number_frames,
        std::uint32_t flags,
        CoreAudioBufferList* buffer_list_in_out,
        std::int64_t* number_frames_out,
        std::uint32_t* flags_out){nullptr};
};
#pragma pack(pop)
// Exact ABI verified in CoreMedia.dll!MTMultitrackAudioProcessingTapCreate (ord 3330, 0x18078E980):
// Natural x64 8-byte alignment! version(+0x00, 4B+4B pad), clientInfo(+0x08), init(+0x10),
// finalize(+0x18), prepare(+0x20), unprepare(+0x28), process(+0x30); total = 56 (0x38) bytes!
struct CoreMediaMultitrackTapCallbacksV0 {
    std::int32_t version{0};
    void* clientInfo{nullptr};
    void (*init)(void* tap, void* client_info, void** storage_out){nullptr};
    void (*finalize)(void* tap){nullptr};
    void (*prepare)(void* tap, std::int32_t track_id, std::int64_t max_frames, const CoreAudioASBD* fmt){nullptr};
    void (*unprepare)(void* tap, std::int32_t track_id){nullptr};
    void (*process)(
        void* tap,
        std::int32_t track_id,
        std::int64_t number_frames,
        std::uint32_t flags,
        CoreAudioBufferList* buffer_list_in_out,
        std::int64_t* number_frames_out,
        std::uint32_t* flags_out){nullptr};
};
static_assert(sizeof(CoreMediaMultitrackTapCallbacksV0) == 56, "Multitrack V0 callbacks must be 56 bytes on x64");
static_assert(offsetof(CoreMediaMultitrackTapCallbacksV0, process) == 0x30, "process must be at +0x30");

struct TapFadeContext {
    // mode: 0 = PassThrough (100% bit-exact zero-write), 1 = OutgoingA, 2 = IncomingB
    std::atomic<std::uint32_t> mode{0u};
    std::atomic<std::uint32_t> arm_gen{0u};
    std::atomic<bool> prepared{false};
    std::atomic<bool> ever_processed{false};
    std::atomic<std::uint32_t> reported_channels{0u};
    std::atomic<double> reported_sample_rate{0.0};
    std::array<betteram::core::TapTransitionConfig, 4> pending_cfgs{};
    betteram::core::TapTransitionDsp dsp{};

    std::uint32_t last_seen_arm_gen{0u};
    double expected_next_pts_sec{0.0};
    bool has_last_pts{false};
    double sample_rate{48000.0};
    std::uint32_t channels{2u};
    std::uint32_t bits_per_channel{32u};
    bool is_float{true};
    bool is_non_interleaved{false};
    bool logged_prepare{false};
    bool logged_first_process{false};
    bool logged_halfway{false};
    bool logged_done{false};
    bool logged_layout_err{false};
    char role[24]{};

    void arm_config(const betteram::core::TapTransitionConfig& cfg) noexcept {
        const std::uint32_t next_gen = arm_gen.load(std::memory_order_relaxed) + 1u;
        pending_cfgs[next_gen & 3u] = cfg;
        mode.store(static_cast<std::uint32_t>(cfg.role), std::memory_order_relaxed);
        arm_gen.store(next_gen, std::memory_order_release);
    }

    void disarm() noexcept {
        betteram::core::TapTransitionConfig off{};
        off.role = betteram::core::DeckRole::PassThrough;
        off.archetype = betteram::core::TapTransitionArchetype::PassThrough;
        arm_config(off);
    }
};

// Lock-free 128-slot (tap, item) -> context lookup table (immune to CoreMedia internal struct offsets).
struct TapContextSlot {
    std::atomic<void*> tap{nullptr};
    std::atomic<void*> item{nullptr};
    std::atomic<TapFadeContext*> ctx{nullptr};
};
std::array<TapContextSlot, 128> g_tap_slots{};

void register_tap_context(void* tap, TapFadeContext* ctx) noexcept {
    if (!tap || !ctx) return;
    for (auto& slot : g_tap_slots) {
        void* expected = nullptr;
        if (slot.tap.compare_exchange_strong(expected, tap, std::memory_order_acq_rel)) {
            slot.item.store(nullptr, std::memory_order_relaxed);
            slot.ctx.store(ctx, std::memory_order_release);
            return;
        }
    }
}

void bind_tap_to_item(void* tap, void* item) noexcept {
    if (!tap || !item) return;
    // Clear any stale item binding from a freed CFPlayerItem address reused by the allocator
    // (preserving slot.tap & slot.ctx so tap_cb_finalize still frees the old TapFadeContext cleanly).
    for (auto& slot : g_tap_slots) {
        if (slot.tap.load(std::memory_order_acquire) != tap &&
            slot.item.load(std::memory_order_acquire) == item) {
            slot.item.store(nullptr, std::memory_order_release);
        }
    }
    for (auto& slot : g_tap_slots) {
        if (slot.tap.load(std::memory_order_acquire) == tap) {
            slot.item.store(item, std::memory_order_release);
            return;
        }
    }
}

[[nodiscard]] TapFadeContext* lookup_tap_context(void* tap) noexcept {
    if (!tap) return nullptr;
    for (auto& slot : g_tap_slots) {
        if (slot.tap.load(std::memory_order_acquire) == tap) {
            return slot.ctx.load(std::memory_order_acquire);
        }
    }
    return nullptr;
}

[[nodiscard]] TapFadeContext* lookup_tap_context_for_item(void* item) noexcept {
    if (!item) return nullptr;
    for (auto& slot : g_tap_slots) {
        if (slot.item.load(std::memory_order_acquire) == item &&
            slot.tap.load(std::memory_order_acquire) != nullptr) {
            return slot.ctx.load(std::memory_order_acquire);
        }
    }
    return nullptr;
}

[[nodiscard]] bool is_our_fade_tap(void* tap) noexcept {
    return tap != nullptr && lookup_tap_context(tap) != nullptr;
}

[[nodiscard]] TapFadeContext* unregister_tap_context(void* tap) noexcept {
    if (!tap) return nullptr;
    for (auto& slot : g_tap_slots) {
        if (slot.tap.load(std::memory_order_acquire) == tap) {
            TapFadeContext* ctx = slot.ctx.exchange(nullptr, std::memory_order_acq_rel);
            slot.item.store(nullptr, std::memory_order_relaxed);
            slot.tap.store(nullptr, std::memory_order_release);
            return ctx;
        }
    }
    return nullptr;
}

void tap_cb_init(void* tap, void* client_info, void** storage_out) noexcept {
    auto* ctx = static_cast<TapFadeContext*>(client_info);
    if (storage_out) {
        *storage_out = ctx;
    }
    register_tap_context(tap, ctx);
}

void tap_cb_finalize(void* tap) noexcept {
    TapFadeContext* ctx = unregister_tap_context(tap);
    delete ctx;
}

void tap_cb_prepare(void* tap, std::int64_t max_frames, const CoreAudioASBD* fmt) noexcept {
    TapFadeContext* ctx = lookup_tap_context(tap);
    if (!ctx) return;
    if (fmt && fmt->mSampleRate >= 8000.0 && fmt->mSampleRate <= 384000.0) {
        ctx->sample_rate = fmt->mSampleRate;
        ctx->channels = (fmt->mChannelsPerFrame >= 1u && fmt->mChannelsPerFrame <= 16u)
            ? fmt->mChannelsPerFrame
            : 2u;
        ctx->bits_per_channel = (fmt->mBitsPerChannel > 0u) ? fmt->mBitsPerChannel : 32u;
        ctx->is_float = (fmt->mFormatFlags & 1u) != 0u;
        ctx->is_non_interleaved = (fmt->mFormatFlags & 32u) != 0u;
        ctx->reported_channels.store(ctx->channels, std::memory_order_release);
        ctx->reported_sample_rate.store(ctx->sample_rate, std::memory_order_release);
    }

    // Allocate & prepare TapTransitionDsp ONCE here off the real-time audio callback!
    // CRITICAL: CoreMedia calls unprepare -> prepare whenever the user seeks or pauses/resumes.
    // On initial cold-start prepare (ever_processed == false), keep last_seen_arm_gen == 0 so a
    // pre-armed IncomingB transition runs normally. On ANY re-prepare AFTER audio has already played
    // (user skipped into the middle of an automix or sought later in the song), NEVER reset
    // last_seen_arm_gen to 0 — advance it to current arm_gen so the stale fade-in never restarts!
    try {
        const bool is_reprepare_after_audio = ctx->ever_processed.load(std::memory_order_acquire);
        const std::uint32_t prev_mode = ctx->mode.load(std::memory_order_acquire);
        ctx->dsp.prepare(ctx->sample_rate, ctx->channels);
        ctx->has_last_pts = false;
        ctx->expected_next_pts_sec = 0.0;
        if (is_reprepare_after_audio) {
            const std::uint32_t cur_gen = ctx->arm_gen.load(std::memory_order_acquire);
            ctx->last_seen_arm_gen = cur_gen;
            ctx->mode.store(0u, std::memory_order_release);
            if (prev_mode == static_cast<std::uint32_t>(betteram::core::DeckRole::IncomingB) &&
                g_avcf.active_overlap_start_tick_ms.load(std::memory_order_acquire) != 0u) {
                g_avcf.active_overlap_seek_cancelled.store(true, std::memory_order_release);
            }
            try {
                g_avcf.logger.enqueue(std::string("TAP_REPREPARE_DISARMED role=") + ctx->role +
                                      " gen=" + std::to_string(cur_gen) +
                                      " prev_mode=" + std::to_string(prev_mode) + " (seek_or_flush)");
            } catch (...) {}
        }
        ctx->prepared.store(true, std::memory_order_release);
        if (!g_avcf.lead_item_ever_audible.load(std::memory_order_acquire) &&
            g_avcf.active_overlap_start_tick_ms.load(std::memory_order_acquire) == 0u) {
            g_avcf.lead_tap_prepare_tick_ms.store(GetTickCount64(), std::memory_order_release);
        }
    } catch (...) {
        ctx->prepared.store(false, std::memory_order_release);
    }

    if (!ctx->logged_prepare) {
        ctx->logged_prepare = true;
        try {
            std::ostringstream oss;
            oss << "TAP_PREPARE role=" << ctx->role
                << " tap=" << format_ptr(tap)
                << " max_frames=" << max_frames
                << " sr=" << std::fixed << std::setprecision(0) << ctx->sample_rate
                << " ch=" << ctx->channels
                << " bits=" << ctx->bits_per_channel
                << " flt=" << (ctx->is_float ? "1" : "0")
                << " nonint=" << (ctx->is_non_interleaved ? "1" : "0")
                << " mode=" << ctx->mode.load(std::memory_order_relaxed);
            g_avcf.logger.enqueue(oss.str());
        } catch (...) {}
    }
}

void tap_cb_unprepare(void* /*tap*/) noexcept {}

void tap_cb_mt_prepare(void* tap, std::int32_t /*track_id*/, std::int64_t max_frames, const CoreAudioASBD* fmt) noexcept {
    tap_cb_prepare(tap, max_frames, fmt);
}

void tap_cb_mt_unprepare(void* tap, std::int32_t /*track_id*/) noexcept {
    tap_cb_unprepare(tap);
}

void tap_process_buffers(
    TapFadeContext* ctx,
    CoreAudioBufferList* buf_list,
    std::int64_t frames_out,
    const CMTimeRange& time_range) noexcept;

void tap_cb_mt_process(
    void* tap,
    std::int32_t track_id,
    std::int64_t number_frames,
    std::uint32_t /*flags*/,
    CoreAudioBufferList* buf_list,
    std::int64_t* number_frames_out,
    std::uint32_t* flags_out) noexcept {
    thread_local bool s_tap_thread_boosted = false;
    if (!s_tap_thread_boosted) {
        s_tap_thread_boosted = true;
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    }
    if (!g_avcf.syms.mt_audio_tap_get_track_source_audio || !buf_list || !number_frames_out || !flags_out) {
        return;
    }
    CMTimeRange time_range{};
    const std::int32_t status = g_avcf.syms.mt_audio_tap_get_track_source_audio(
        tap, track_id, number_frames, buf_list, flags_out, &time_range, number_frames_out);
    if (status != 0 || *number_frames_out <= 0) {
        return;
    }
    TapFadeContext* ctx = lookup_tap_context(tap);
    if (!ctx) return;
    tap_process_buffers(ctx, buf_list, *number_frames_out, time_range);
}

void tap_cb_process(
    void* tap,
    std::int64_t number_frames,
    std::uint32_t /*flags*/,
    CoreAudioBufferList* buf_list,
    std::int64_t* number_frames_out,
    std::uint32_t* flags_out) noexcept {
    thread_local bool s_tap_thread_boosted = false;
    if (!s_tap_thread_boosted) {
        s_tap_thread_boosted = true;
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    }
    if (!g_avcf.syms.mt_audio_tap_get_source_audio || !buf_list || !number_frames_out || !flags_out) {
        return;
    }
    CMTimeRange time_range{};
    const std::int32_t status = g_avcf.syms.mt_audio_tap_get_source_audio(
        tap, number_frames, buf_list, flags_out, &time_range, number_frames_out);
    if (status != 0 || *number_frames_out <= 0) {
        return;
    }

    TapFadeContext* ctx = lookup_tap_context(tap);
    if (!ctx) return;
    tap_process_buffers(ctx, buf_list, *number_frames_out, time_range);
}

void tap_process_buffers(
    TapFadeContext* ctx,
    CoreAudioBufferList* buf_list,
    std::int64_t frames_out,
    const CMTimeRange& time_range) noexcept {
    const std::uint32_t nbufs = buf_list->mNumberBuffers;
    if (nbufs == 0u || nbufs > 16u) {
        return;
    }

    // Defensive layout validation: check 64-bit aligned AudioBufferList (+0x08) vs 4-byte packed (+0x04).
    const CoreAudioBuffer* buffers = buf_list->mBuffers;
    if (buffers[0].mData == nullptr || buffers[0].mNumberChannels == 0u || buffers[0].mNumberChannels > 16u ||
        buffers[0].mDataByteSize == 0u) {
        if (!ctx->logged_layout_err) {
            ctx->logged_layout_err = true;
            try {
                const auto* raw32 = reinterpret_cast<const std::uint32_t*>(buf_list);
                std::ostringstream oss;
                oss << "TAP_LAYOUT_WARN role=" << ctx->role
                    << " nbufs=" << nbufs
                    << " w0=0x" << std::hex << raw32[0]
                    << " w1=0x" << raw32[1]
                    << " w2=0x" << raw32[2]
                    << " w3=0x" << raw32[3]
                    << " w4=0x" << raw32[4]
                    << " w5=0x" << raw32[5] << std::dec;
                g_avcf.logger.enqueue(oss.str());
            } catch (...) {}
        }
        return;
    }

    const std::uint64_t frames = static_cast<std::uint64_t>(frames_out);
    ctx->ever_processed.store(true, std::memory_order_release);

    // Point A Dual-Point Silent-Start Oracle telemetry (runs ONLY until the track is confirmed audible at WASAPI,
    // so zero extra audio-thread work for 99.9% of every song!).
    if (!g_avcf.lead_item_ever_audible.load(std::memory_order_acquire) &&
        g_avcf.active_overlap_start_tick_ms.load(std::memory_order_acquire) == 0u) {
        const std::uint64_t now_tap_ms = GetTickCount64();
        const std::uint64_t insert_ms = g_avcf.lead_item_insert_tick_ms.load(std::memory_order_acquire);
        if (insert_ms > 0u && g_avcf.lead_tap_first_process_tick_ms.load(std::memory_order_relaxed) < insert_ms) {
            g_avcf.lead_tap_first_process_tick_ms.store(now_tap_ms, std::memory_order_release);
        }
        float tap_pk = 0.0f;
        if (ctx->is_float && ctx->bits_per_channel == 32u) {
            const std::uint32_t scan_bufs = std::min<std::uint32_t>(nbufs, 2u);
            for (std::uint32_t b = 0u; b < scan_bufs; ++b) {
                const auto* sdata = reinterpret_cast<const float*>(buffers[b].mData);
                const std::uint32_t scount = buffers[b].mDataByteSize / sizeof(float);
                if (!sdata || scount == 0u) continue;
                for (std::uint32_t i = 0u; i < scount; i += 4u) {
                    const float v = std::abs(sdata[i]);
                    if (std::isfinite(v) && v > tap_pk) {
                        tap_pk = v;
                    }
                }
            }
        }
        g_avcf.lead_tap_last_peak.store(tap_pk, std::memory_order_relaxed);
        if (tap_pk >= 0.002f) {
            g_avcf.lead_tap_last_audible_tick_ms.store(now_tap_ms, std::memory_order_release);
        }
    }

    if (!ctx->logged_first_process) {
        ctx->logged_first_process = true;
        g_avcf.volume_reassert_pending.store(true, std::memory_order_release);
        try {
            std::ostringstream oss;
            oss << "TAP_FIRST_PROCESS role=" << ctx->role
                << " frames=" << frames
                << " nbufs=" << nbufs
                << " buf0_ch=" << buffers[0].mNumberChannels
                << " buf0_bytes=" << buffers[0].mDataByteSize
                << " flt=" << (ctx->is_float ? "1" : "0")
                << " bits=" << ctx->bits_per_channel
                << " mode=" << ctx->mode.load(std::memory_order_relaxed);
            g_avcf.logger.enqueue(oss.str());
        } catch (...) {}
    }

    // Check if an arm/disarm transition was triggered by the controller thread (0 heap allocs!).
    const std::uint32_t cur_arm_gen = ctx->arm_gen.load(std::memory_order_acquire);
    if (cur_arm_gen != ctx->last_seen_arm_gen) {
        ctx->last_seen_arm_gen = cur_arm_gen;
        const betteram::core::TapTransitionConfig cfg = ctx->pending_cfgs[cur_arm_gen & 3u];
        ctx->logged_halfway = false;
        ctx->logged_done = false;
        ctx->has_last_pts = false;
        if (cfg.role == betteram::core::DeckRole::PassThrough) {
            // Smoothly ramp IncomingB back to 1.0 if already mid-fade (instant PassThrough if unplayed or OutgoingA).
            ctx->dsp.soft_disarm();
        } else if (ctx->prepared.load(std::memory_order_acquire)) {
            ctx->dsp.arm(cfg);
            try {
                std::ostringstream oss;
                oss << "TAP_ARMED role=" << ctx->role
                    << " deck=" << static_cast<std::uint32_t>(cfg.role)
                    << " arch=" << betteram::core::tap_transition_archetype_label(cfg.archetype)
                    << " delay=" << std::fixed << std::setprecision(2) << cfg.delay_sec << "s"
                    << " dur=" << cfg.duration_sec << "s"
                    << " tempo=" << std::setprecision(3) << cfg.target_tempo_ratio
                    << " st=" << std::setprecision(1) << cfg.semitone_nudge
                    << " spatial=" << (cfg.enable_spatial_handoff ? "1" : "0");
                g_avcf.logger.enqueue(oss.str());
            } catch (...) {}
        }
    }

    // Audio-thread instant seek detection: if the buffer PTS jumps discontinuously while a
    // transition is armed (even when CoreMedia seeks without calling unprepare/prepare), disarm
    // immediately to 100% full-volume PassThrough so volume never drops or restarts the fade!
    const bool pts_valid = cmtime_is_numeric(time_range.start);
    const double pts_sec = pts_valid ? cmtime_to_seconds(time_range.start) : 0.0;
    if (pts_valid && std::isfinite(pts_sec)) {
        if (ctx->dsp.is_armed() && ctx->has_last_pts &&
            std::abs(pts_sec - ctx->expected_next_pts_sec) > 0.65) {
            const bool was_b = (ctx->dsp.role() == betteram::core::DeckRole::IncomingB);
            ctx->dsp.soft_disarm();
            ctx->mode.store(0u, std::memory_order_release);
            if (was_b && g_avcf.active_overlap_start_tick_ms.load(std::memory_order_acquire) != 0u) {
                g_avcf.active_overlap_seek_cancelled.store(true, std::memory_order_release);
            }
            try {
                std::ostringstream oss;
                oss << "TAP_SEEK_DISARMED role=" << ctx->role
                    << " expected_pts=" << std::fixed << std::setprecision(2) << ctx->expected_next_pts_sec
                    << "s got_pts=" << pts_sec << "s";
                g_avcf.logger.enqueue(oss.str());
            } catch (...) {}
        }
        if (ctx->sample_rate > 1000.0) {
            ctx->expected_next_pts_sec = pts_sec + (static_cast<double>(frames) / ctx->sample_rate);
            ctx->has_last_pts = true;
        }
    }

    // 100% bit-exact zero-write pass-through during normal playback & after IncomingB finishes!
    if (!ctx->dsp.is_armed()) {
        return;
    }

    const bool is_f32 = ctx->is_float && ctx->bits_per_channel == 32u;
    const bool is_i16 = !ctx->is_float && ctx->bits_per_channel == 16u;
    if (!is_f32 && !is_i16) {
        return;
    }

    const bool is_fade_in = (ctx->dsp.role() == betteram::core::DeckRole::IncomingB);
    const bool planar = (nbufs > 1u);

    if (is_f32) {
        if (!planar) {
            auto* pcm = static_cast<float*>(buffers[0].mData);
            const std::uint32_t ch = std::max(1u, buffers[0].mNumberChannels);
            const std::uint64_t max_frames = buffers[0].mDataByteSize / (sizeof(float) * ch);
            const std::uint64_t n = std::min(frames, max_frames);
            if (n > 0u) {
                ctx->dsp.process_interleaved_f32(pcm, ch, static_cast<std::size_t>(n));
            }
        } else {
            float* ptrs[16]{};
            std::uint32_t valid_ch = 0u;
            std::uint64_t min_frames = frames;
            for (std::uint32_t b = 0u; b < nbufs && valid_ch < 16u; ++b) {
                if (!buffers[b].mData) continue;
                const std::uint64_t max_f = buffers[b].mDataByteSize / sizeof(float);
                min_frames = std::min(min_frames, max_f);
                ptrs[valid_ch++] = static_cast<float*>(buffers[b].mData);
            }
            if (valid_ch > 0u && min_frames > 0u) {
                ctx->dsp.process_planar_f32(ptrs, valid_ch, static_cast<std::size_t>(min_frames));
            }
        }
    } else if (is_i16 && !planar) {
        auto* pcm = static_cast<std::int16_t*>(buffers[0].mData);
        const std::uint32_t ch = std::max(1u, buffers[0].mNumberChannels);
        const std::uint64_t max_frames = buffers[0].mDataByteSize / (sizeof(std::int16_t) * ch);
        const std::uint64_t n = std::min(frames, max_frames);
        if (n > 0u) {
            ctx->dsp.process_interleaved_i16(pcm, ch, static_cast<std::size_t>(n));
        }
    }

    const float end_p = ctx->dsp.progress();
    if (!ctx->logged_halfway && end_p >= 0.50f) {
        ctx->logged_halfway = true;
        try {
            g_avcf.logger.enqueue(std::string("TAP_FADE_50PCT role=") + ctx->role +
                                  (is_fade_in ? " mode=fade_in" : " mode=fade_out"));
        } catch (...) {}
    }
    if (!ctx->logged_done && (ctx->dsp.is_done() || end_p >= 0.995f)) {
        ctx->logged_done = true;
        if (is_fade_in) {
            ctx->mode.store(0u, std::memory_order_release);
        }
        try {
            g_avcf.logger.enqueue(std::string("TAP_FADE_DONE role=") + ctx->role +
                                  (is_fade_in ? " mode=fade_in" : " mode=fade_out"));
        } catch (...) {}
    }
}

[[nodiscard]] void* create_fade_audio_tap(
    const betteram::core::TapTransitionConfig& initial_cfg,
    const char* role) noexcept {
    if (!g_avcf.syms.can_audio_tap()) {
        return nullptr;
    }
    auto* ctx = new (std::nothrow) TapFadeContext();
    if (!ctx) return nullptr;
    if (initial_cfg.role != betteram::core::DeckRole::PassThrough) {
        ctx->arm_config(initial_cfg);
    }
    if (role) {
        const std::size_t n = std::min(std::strlen(role), sizeof(ctx->role) - 1u);
        std::memcpy(ctx->role, role, n);
        ctx->role[n] = '\0';
    }

    void* tap_out = nullptr;
    std::int32_t st = -1;
    if (g_avcf.syms.mt_multitrack_tap_create && g_avcf.syms.mt_audio_tap_get_track_source_audio) {
        // Prefer CoreMedia MTMultitrackAudioProcessingTapCreate (ord 3330) — exact tap type used by
        // AMPLibraryAgent.exe for AVCFPlayerItemSetAudioTapProcessor!
        CoreMediaMultitrackTapCallbacksV0 mt_cbs{};
        mt_cbs.version = 0;
        mt_cbs.clientInfo = ctx;
        mt_cbs.init = &tap_cb_init;
        mt_cbs.finalize = &tap_cb_finalize;
        mt_cbs.prepare = &tap_cb_mt_prepare;
        mt_cbs.unprepare = &tap_cb_mt_unprepare;
        mt_cbs.process = &tap_cb_mt_process;
        st = g_avcf.syms.mt_multitrack_tap_create(nullptr, &mt_cbs, 2u /* PostEffects */, &tap_out);
    } else if (g_avcf.syms.mt_audio_tap_create && g_avcf.syms.mt_audio_tap_get_source_audio) {
        CoreMediaAudioTapCallbacks cbs{};
        cbs.version = 0;
        cbs.clientInfo = ctx;
        cbs.init = &tap_cb_init;
        cbs.finalize = &tap_cb_finalize;
        cbs.prepare = &tap_cb_prepare;
        cbs.unprepare = &tap_cb_unprepare;
        cbs.process = &tap_cb_process;
        st = g_avcf.syms.mt_audio_tap_create(nullptr, &cbs, 2u, &tap_out);
    }
    if (st != 0 || !tap_out) {
        delete ctx;
        try {
            g_avcf.logger.enqueue(
                std::string("TAP_CREATE_FAILED role=") + (role ? role : "?") + " status=" + std::to_string(st));
        } catch (...) {}
        return nullptr;
    }
    return tap_out;
}

[[nodiscard]] AvcfTapTransitionParams read_transition_params() noexcept {
    std::scoped_lock lk(g_avcf.overlap_state_mu);
    return g_avcf.transition_params;
}

void mark_prearm_deglitch_window(double lead_in_sec) noexcept {
    const double win_sec = std::clamp(lead_in_sec + 1.25, 1.0, 4.0);
    const std::uint64_t until_ms = GetTickCount64() + static_cast<std::uint64_t>(win_sec * 1000.0);
    g_avcf.prearm_window_until_tick_ms.store(until_ms, std::memory_order_release);
}

void clear_prearm_deglitch_window() noexcept {
    g_avcf.prearm_window_until_tick_ms.store(0u, std::memory_order_release);
}

[[nodiscard]] bool is_next_item_prepared(void* player, void* item_a) noexcept {
    if (!player || !g_avcf.syms.queue_player_copy_current_items ||
        !g_avcf.syms.cf_array_get_count || !g_avcf.syms.cf_array_get_value_at_index ||
        !g_avcf.syms.cf_release) {
        return false;
    }
    void* items = g_avcf.syms.queue_player_copy_current_items(player);
    if (!items) return false;
    bool ready = false;
    const std::intptr_t cnt = g_avcf.syms.cf_array_get_count(items);
    for (std::intptr_t i = 0; i < cnt; ++i) {
        void* cand = const_cast<void*>(g_avcf.syms.cf_array_get_value_at_index(items, i));
        if (cand && cand != item_a) {
            if (TapFadeContext* ctx_b = lookup_tap_context_for_item(cand)) {
                ready = ctx_b->prepared.load(std::memory_order_acquire);
            }
            break;
        }
    }
    g_avcf.syms.cf_release(items);
    return ready;
}

void disarm_next_item_tap(void* player, void* item_a) noexcept {
    if (!player || !g_avcf.syms.queue_player_copy_current_items ||
        !g_avcf.syms.cf_array_get_count || !g_avcf.syms.cf_array_get_value_at_index ||
        !g_avcf.syms.cf_release) {
        return;
    }
    void* items = g_avcf.syms.queue_player_copy_current_items(player);
    if (!items) return;
    const std::intptr_t cnt = g_avcf.syms.cf_array_get_count(items);
    for (std::intptr_t i = 0; i < cnt; ++i) {
        void* cand = const_cast<void*>(g_avcf.syms.cf_array_get_value_at_index(items, i));
        if (cand && cand != item_a) {
            if (TapFadeContext* ctx_b = lookup_tap_context_for_item(cand)) {
                ctx_b->disarm();
            }
            break;
        }
    }
    g_avcf.syms.cf_release(items);
}

void call_orig_set_audio_tap(void* item, void* tap) noexcept {
    if (!item) return;
    auto fn = reinterpret_cast<AvcfResolvedSymbols::PlayerItemSetAudioTapProcessorFn>(
        g_avcf.orig_item_set_audio_tap.load(std::memory_order_acquire));
    if (!fn) {
        fn = g_avcf.syms.item_set_audio_tap_processor;
    }
    if (fn) {
        fn(item, tap);
    }
}

void attach_isolated_overlap_taps(
    void* player,
    void* item_a,
    double delay_a_sec,
    double blend_sec,
    const char* reason) noexcept {
    if (!item_a || !g_avcf.syms.can_audio_tap() || !g_avcf.syms.cf_retain || !g_avcf.syms.cf_release) {
        return;
    }

    void* item_b_retained = nullptr;
    if (player && g_avcf.syms.queue_player_copy_current_items &&
        g_avcf.syms.cf_array_get_count && g_avcf.syms.cf_array_get_value_at_index) {
        void* items = g_avcf.syms.queue_player_copy_current_items(player);
        if (items) {
            const std::intptr_t cnt = g_avcf.syms.cf_array_get_count(items);
            for (std::intptr_t i = 0; i < cnt; ++i) {
                void* cand = const_cast<void*>(g_avcf.syms.cf_array_get_value_at_index(items, i));
                if (cand && cand != item_a) {
                    item_b_retained = const_cast<void*>(g_avcf.syms.cf_retain(cand));
                    break;
                }
            }
            g_avcf.syms.cf_release(items);
        }
    }

    const AvcfTapTransitionParams params = read_transition_params();
    const auto arch = (params.archetype >= 1u && params.archetype <= 6u)
        ? static_cast<betteram::core::TapTransitionArchetype>(params.archetype)
        : betteram::core::TapTransitionArchetype::BeatmatchBassSwap;

    // Prefer arming the pre-wired isolated per-item taps attached BEFORE AVCFQueuePlayerInsertItem
    // (WMF audio pipeline binds AudioProcessingTap once at item prepare time!).
    TapFadeContext* prewired_a = lookup_tap_context_for_item(item_a);
    TapFadeContext* prewired_b = item_b_retained ? lookup_tap_context_for_item(item_b_retained) : nullptr;

    auto detect_spatial = [](void* item, TapFadeContext* ctx) noexcept -> bool {
        if (item && g_avcf.syms.item_is_rendering_spatial_audio &&
            g_avcf.syms.item_is_rendering_spatial_audio(item) != 0u) {
            return true;
        }
        if (ctx && ctx->reported_channels.load(std::memory_order_acquire) >= 6u) {
            return true;
        }
        return false;
    };
    const bool item_a_spatial = detect_spatial(item_a, prewired_a);
    const bool item_b_spatial = detect_spatial(item_b_retained, prewired_b);

    betteram::core::TapTransitionConfig cfg_a{};
    cfg_a.role = betteram::core::DeckRole::OutgoingA;
    cfg_a.archetype = arch;
    cfg_a.delay_sec = std::max(0.0, delay_a_sec);
    cfg_a.duration_sec = std::clamp(blend_sec, 0.25, 24.0);
    cfg_a.bass_swap_point = std::clamp(params.bass_swap_point, 0.35, 0.65);
    cfg_a.beat_period_sec = std::clamp(params.beat_period_sec, 0.25, 1.25);
    cfg_a.target_tempo_ratio = std::clamp(params.target_tempo_ratio, 0.92, 1.08);
    cfg_a.semitone_nudge = std::clamp(params.semitone_nudge, -1.0f, 1.0f);
    cfg_a.loudness_jump_db = std::clamp(params.loudness_jump_db, -24.0f, 24.0f);
    cfg_a.vocal_carve_depth_db = std::clamp(params.vocal_carve_depth_db, -12.0f, 0.0f);
    cfg_a.enable_tempo_stretch = true;
    cfg_a.enable_harmonic_key_lock = params.enable_harmonic_key_lock;
    cfg_a.enable_spatial_handoff = params.enable_spatial_handoff;
    cfg_a.is_spatial_atmos = item_a_spatial;
    cfg_a.atmos_gain_trim_db = std::clamp(-params.atmos_gain_trim_db * 0.35f, -3.5f, 3.0f);

    betteram::core::TapTransitionConfig cfg_b = cfg_a;
    cfg_b.role = betteram::core::DeckRole::IncomingB;
    cfg_b.delay_sec = 0.0;
    cfg_b.target_tempo_ratio = 1.0;
    cfg_b.semitone_nudge = 0.0f;
    cfg_b.is_spatial_atmos = item_b_spatial;
    cfg_b.atmos_gain_trim_db = std::clamp(params.atmos_gain_trim_db, -10.0f, 7.0f);

    void* tap_a = nullptr;
    void* tap_b = nullptr;
    if (prewired_a) {
        prewired_a->arm_config(cfg_a);
    } else {
        tap_a = create_fade_audio_tap(cfg_a, "itemA_fade_out");
        if (tap_a) bind_tap_to_item(tap_a, item_a);
    }

    if (item_b_retained) {
        if (prewired_b) {
            prewired_b->arm_config(cfg_b);
        } else {
            tap_b = create_fade_audio_tap(cfg_b, "itemB_fade_in");
            if (tap_b) bind_tap_to_item(tap_b, item_b_retained);
        }
    }

    // Swap any newly created fallback taps into global state under lock; release stale outside lock.
    void* old_item_b = nullptr;
    void* old_tap_a = nullptr;
    void* old_tap_b = nullptr;
    void* restore_apple_tap = nullptr;
    const bool have_a = (prewired_a != nullptr) || (tap_a != nullptr);
    {
        std::scoped_lock lk(g_avcf.overlap_state_mu);
        old_item_b = g_avcf.retained_active_item_b;
        old_tap_a = g_avcf.active_tap_a;
        old_tap_b = g_avcf.active_tap_b;
        if (old_item_b && g_avcf.apple_default_tap) {
            restore_apple_tap = const_cast<void*>(g_avcf.syms.cf_retain(g_avcf.apple_default_tap));
        }

        g_avcf.active_tap_a = tap_a;
        g_avcf.retained_active_item_b = (item_b_retained && tap_b) ? item_b_retained : nullptr;
        g_avcf.active_tap_b = (item_b_retained && tap_b) ? tap_b : nullptr;
        if (item_a == g_avcf.retained_active_item_a) {
            g_avcf.overlap_taps_attached_active = have_a;
        }
        if (item_a == g_avcf.retained_scheduled_item_a) {
            g_avcf.overlap_taps_attached_scheduled = have_a;
        }
    }
    g_avcf.isolated_taps_handling_overlap.store(have_a, std::memory_order_release);

    if (old_item_b) {
        call_orig_set_audio_tap(old_item_b, restore_apple_tap);
        g_avcf.syms.cf_release(old_item_b);
    }
    if (restore_apple_tap) {
        g_avcf.syms.cf_release(restore_apple_tap);
    }
    if (old_tap_a) g_avcf.syms.cf_release(old_tap_a);
    if (old_tap_b) g_avcf.syms.cf_release(old_tap_b);

    if (item_b_retained && !tap_b) {
        g_avcf.syms.cf_release(item_b_retained);
        item_b_retained = nullptr;
    }

    if (tap_a) {
        call_orig_set_audio_tap(item_a, tap_a);
    }
    if (item_b_retained && tap_b) {
        call_orig_set_audio_tap(item_b_retained, tap_b);
    }

    try {
        std::ostringstream oss;
        oss << "OVERLAP_TAPS_ATTACHED reason=" << (reason ? reason : "unknown")
            << " arch=" << betteram::core::tap_transition_archetype_label(arch)
            << " itemA=" << format_ptr(item_a)
            << " prewiredA=" << (prewired_a ? "1" : "0")
            << " tapA=" << format_ptr(tap_a)
            << " delayA=" << std::fixed << std::setprecision(2) << delay_a_sec << "s"
            << " blend=" << blend_sec << "s"
            << " prewiredB=" << (prewired_b ? "1" : "0")
            << " prepB=" << ((prewired_b && prewired_b->prepared.load(std::memory_order_acquire)) ? "1" : "0")
            << " atmosA=" << (item_a_spatial ? "1" : "0")
            << " atmosB=" << (item_b_spatial ? "1" : "0")
            << " trimDb=" << std::setprecision(1) << cfg_b.atmos_gain_trim_db
            << " tapB=" << format_ptr(tap_b);
        g_avcf.logger.enqueue(oss.str());
    } catch (...) {}
}

[[nodiscard]] std::string describe_item_times(void* item) {
    if (!item) return "item=null";
    std::ostringstream oss;
    bool need_space = false;
    if (g_avcf.syms.item_get_current_time) {
        const CMTime cur = g_avcf.syms.item_get_current_time(item);
        oss << "cur=" << format_cmtime(cur);
        need_space = true;
        if (cmtime_is_numeric(cur)) {
            const double sec = cmtime_to_seconds(cur);
            if (std::isfinite(sec)) {
                g_avcf.last_item_current_sec.store(sec, std::memory_order_relaxed);
            }
        }
    }
    if (g_avcf.syms.item_get_duration) {
        if (need_space) oss << " ";
        const CMTime dur = g_avcf.syms.item_get_duration(item);
        oss << "dur=" << format_cmtime(dur);
        need_space = true;
        if (cmtime_is_numeric(dur)) {
            const double sec = cmtime_to_seconds(dur);
            if (std::isfinite(sec)) {
                g_avcf.last_item_duration_sec.store(sec, std::memory_order_relaxed);
            }
        }
    }
    if (g_avcf.syms.item_get_advance_time_for_overlap) {
        if (need_space) oss << " ";
        const CMTime adv = g_avcf.syms.item_get_advance_time_for_overlap(item);
        oss << "adv=" << format_cmtime(adv);
        if (cmtime_is_numeric(adv)) {
            const double sec = cmtime_to_seconds(adv);
            if (std::isfinite(sec)) {
                g_avcf.last_advance_time_sec.store(sec, std::memory_order_relaxed);
            }
        }
    }
    return oss.str();
}

// ============================================================================
// Overlap Item Lifetime Retention & Deferred Tap Teardown Helpers
// ============================================================================
// Root causes verified in AMPLibraryAgent.exe + AVFoundationCF.dll + CoreMedia.dll:
//  1. On AVCFPlayerItemStoppedBeingCurrentNotification (at adv_ts), AMPLibraryAgent's
//     ITAVCFQueuePlayer::SetCurrentPlayerItemInternal (0x140b2d670) unregisters overlap
//     observers and drops mCurrentPlayerItem; when itemA's CF refcount hits 0 via
//     ~ITAVCFPlayerItem (0x140b326ad), AVFoundationCF!playerItem_Finalize (0x180052cef)
//     calls FigBaseObjectInvalidate -> CoreMedia!itemoverlap_invalidateInPlayerQueue
//     (0x180207738) -> playeroverlap_exitOutroForItem(player, canceled=1), killing itemA.
//  2. Simultaneously, CMPlayerPlayQueueItemContext (0x140b21248) calls
//     ITMTAudioProcessingTap::RemovePlayerItemFromTap -> AVCFPlayerItemSetAudioTapProcessor(itemA, nullptr),
//     tearing down itemA's active audio tap/effect chain mid-outro.
//  3. CoreMedia!playeroverlap_SetRateCommon (0x1802051e1) unconditionally calls
//     playeroverlap_exitOutroForItem(player, canceled=1) on ANY AVCFPlayerSetRate call
//     while outroItem != nullptr.
//
// Locking discipline: NEVER call CFRelease or AVFoundationCF APIs while holding
// overlap_state_mu; swap pointers under the lock and release outside.

void release_overlap_item_and_deferred_tap(
    void* item, bool apply_deferred_tap_clear, const char* reason) noexcept {
    if (!item) return;
    if (apply_deferred_tap_clear) {
        auto orig_tap = reinterpret_cast<AvcfResolvedSymbols::PlayerItemSetAudioTapProcessorFn>(
            g_avcf.orig_item_set_audio_tap.load(std::memory_order_acquire));
        if (!orig_tap) {
            orig_tap = g_avcf.syms.item_set_audio_tap_processor;
        }
        if (orig_tap) {
            orig_tap(item, nullptr);
        }
        try {
            g_avcf.logger.enqueue(
                std::string("CTRL deferred_audio_tap_clear_applied item=") + format_ptr(item) +
                " reason=" + (reason ? reason : "unknown"));
        } catch (...) {}
    }
    if (g_avcf.syms.cf_release) {
        g_avcf.syms.cf_release(item);
    }
}

void set_retained_scheduled_item_a(void* item) noexcept {
    void* retained_new = nullptr;
    if (item && g_avcf.syms.cf_retain) {
        retained_new = const_cast<void*>(g_avcf.syms.cf_retain(item));
    }

    void* old_item = nullptr;
    bool old_defer = false;
    void* redundant_new = nullptr;
    {
        std::scoped_lock lk(g_avcf.overlap_state_mu);
        if (g_avcf.retained_scheduled_item_a == item && item != nullptr) {
            redundant_new = retained_new;
        } else {
            old_item = g_avcf.retained_scheduled_item_a;
            old_defer = g_avcf.deferred_tap_clear_scheduled;
            if (old_item && g_avcf.scheduled_locked_item_a == old_item &&
                g_avcf.retained_active_item_a != old_item) {
                g_avcf.scheduled_locked_item_a = nullptr;
            }
            g_avcf.retained_scheduled_item_a = retained_new;
            g_avcf.deferred_tap_clear_scheduled = false;
            g_avcf.overlap_taps_attached_scheduled = false;
        }
        g_avcf.scheduled_item_a.store(item, std::memory_order_release);
    }

    if (redundant_new && g_avcf.syms.cf_release) {
        g_avcf.syms.cf_release(redundant_new);
    }
    if (old_item) {
        release_overlap_item_and_deferred_tap(old_item, old_defer, "replaced_scheduled");
    }
}

[[nodiscard]] std::string format_item_cur_sec(void* item) {
    if (!item || !g_avcf.syms.item_get_current_time) {
        return "n/a";
    }
    const CMTime cur = g_avcf.syms.item_get_current_time(item);
    if (!cmtime_is_numeric(cur)) {
        return format_cmtime(cur);
    }
    const double sec = cmtime_to_seconds(cur);
    if (!std::isfinite(sec)) {
        return "nan";
    }
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(3) << sec << "s";
    return oss.str();
}

void finalize_active_overlap(const char* reason) noexcept {
    g_avcf.active_overlap_start_tick_ms.store(0u, std::memory_order_release);
    g_avcf.active_overlap_duration_ms.store(0u, std::memory_order_relaxed);
    g_avcf.active_overlap_last_diag_tick_ms.store(0u, std::memory_order_relaxed);
    g_avcf.active_overlap_seek_cancelled.store(false, std::memory_order_release);
    g_avcf.active_overlap_last_b_cur_sec.store(-1.0, std::memory_order_relaxed);
    g_avcf.active_overlap_last_b_tick_ms.store(0u, std::memory_order_relaxed);

    void* item_a = nullptr;
    bool defer_tap = false;
    bool had_tap_a = false;
    void* item_b_ret = nullptr;
    void* tap_a = nullptr;
    void* tap_b = nullptr;
    void* restore_apple_tap = nullptr;
    {
        std::scoped_lock lk(g_avcf.overlap_state_mu);
        item_a = g_avcf.retained_active_item_a;
        defer_tap = g_avcf.deferred_tap_clear_active;
        had_tap_a = g_avcf.overlap_taps_attached_active;
        if (g_avcf.scheduled_locked_item_a == item_a) {
            g_avcf.scheduled_locked_item_a = nullptr;
        }
        g_avcf.retained_active_item_a = nullptr;
        g_avcf.deferred_tap_clear_active = false;
        g_avcf.overlap_taps_attached_active = false;

        item_b_ret = g_avcf.retained_active_item_b;
        tap_a = g_avcf.active_tap_a;
        tap_b = g_avcf.active_tap_b;
        g_avcf.retained_active_item_b = nullptr;
        g_avcf.active_tap_a = nullptr;
        g_avcf.active_tap_b = nullptr;
        if (item_b_ret && g_avcf.apple_default_tap && g_avcf.syms.cf_retain) {
            restore_apple_tap = const_cast<void*>(g_avcf.syms.cf_retain(g_avcf.apple_default_tap));
        }
    }

    // Restore Apple's original tap onto itemB so it runs 100% stock for the rest of the song!
    if (item_b_ret) {
        call_orig_set_audio_tap(item_b_ret, restore_apple_tap);
        if (g_avcf.syms.cf_release) {
            g_avcf.syms.cf_release(item_b_ret);
        }
    }
    if (restore_apple_tap && g_avcf.syms.cf_release) {
        g_avcf.syms.cf_release(restore_apple_tap);
    }

    if (item_a) {
        CfGuard player_guard(copy_active_queue_player_retained());
        void* item_b = copy_current_item_retained(player_guard.ptr);
        const bool item_a_still_current = (item_b != nullptr && item_a == item_b);
        const bool should_clear_tap = !item_a_still_current && (defer_tap || had_tap_a);
        if (item_a_still_current) {
            // Root Cause #3 fix: NEVER strip the audio tap from the still-playing current item
            // (which forces prewiredA=0 + double WASAPI Stop/Initialize/Start). Disarm back to PassThrough!
            if (TapFadeContext* ctx_a = lookup_tap_context_for_item(item_a)) {
                ctx_a->disarm();
            }
        } else if (item_b != nullptr) {
            // Also overwrite itemB's prewired tap pending_cfgs with PassThrough so a later seek or
            // pause/resume on itemB can NEVER re-trigger its completed IncomingB fade-in!
            if (TapFadeContext* ctx_b = lookup_tap_context_for_item(item_b)) {
                if (ctx_b->mode.load(std::memory_order_acquire) ==
                    static_cast<std::uint32_t>(betteram::core::DeckRole::IncomingB)) {
                    ctx_b->disarm();
                }
            }
        }
        try {
            std::ostringstream oss;
            oss << "OVERLAP_COMPLETE reason=" << (reason ? reason : "unknown")
                << " itemA=" << format_ptr(item_a)
                << " itemA_cur=" << format_item_cur_sec(item_a)
                << " itemB=" << format_ptr(item_b)
                << " itemB_cur=" << format_item_cur_sec(item_b)
                << " deferred_tap_clear=" << (should_clear_tap ? "1" : "0")
                << " kept_live_tap=" << (item_a_still_current ? "1" : "0")
                << " restored_itemB_tap=" << (item_b_ret ? "1" : "0");
            g_avcf.logger.enqueue(oss.str());
        } catch (...) {}
        if (item_b && g_avcf.syms.cf_release) {
            g_avcf.syms.cf_release(item_b);
        }
        release_overlap_item_and_deferred_tap(item_a, should_clear_tap, reason);
    }

    g_avcf.isolated_taps_handling_overlap.store(false, std::memory_order_release);
    g_avcf.volume_reassert_pending.store(true, std::memory_order_release);
    if (tap_a && g_avcf.syms.cf_release) g_avcf.syms.cf_release(tap_a);
    if (tap_b && g_avcf.syms.cf_release) g_avcf.syms.cf_release(tap_b);
}

void release_all_overlap_items(const char* reason) noexcept {
    g_avcf.active_overlap_start_tick_ms.store(0u, std::memory_order_release);
    g_avcf.active_overlap_duration_ms.store(0u, std::memory_order_relaxed);
    g_avcf.active_overlap_last_diag_tick_ms.store(0u, std::memory_order_relaxed);
    g_avcf.active_overlap_seek_cancelled.store(false, std::memory_order_release);
    g_avcf.active_overlap_last_b_cur_sec.store(-1.0, std::memory_order_relaxed);
    g_avcf.active_overlap_last_b_tick_ms.store(0u, std::memory_order_relaxed);
    g_avcf.isolated_taps_handling_overlap.store(false, std::memory_order_release);
    clear_prearm_deglitch_window();
    g_avcf.scheduled_item_a.store(nullptr, std::memory_order_release);
    g_avcf.scheduled_adv_ts_sec.store(0.0, std::memory_order_relaxed);
    g_avcf.scheduled_blend_sec.store(0.0, std::memory_order_relaxed);
    g_avcf.last_logged_jit_item.store(nullptr, std::memory_order_relaxed);
    g_avcf.last_logged_jit_overlap_sec.store(0.0, std::memory_order_relaxed);

    void* sched_item = nullptr;
    bool sched_defer = false;
    bool sched_had_tap = false;
    void* active_item = nullptr;
    bool active_defer = false;
    bool active_had_tap = false;
    void* item_b_ret = nullptr;
    void* tap_a = nullptr;
    void* tap_b = nullptr;
    void* restore_apple_tap = nullptr;
    {
        std::scoped_lock lk(g_avcf.overlap_state_mu);
        sched_item = g_avcf.retained_scheduled_item_a;
        sched_defer = g_avcf.deferred_tap_clear_scheduled;
        sched_had_tap = g_avcf.overlap_taps_attached_scheduled;
        g_avcf.retained_scheduled_item_a = nullptr;
        g_avcf.deferred_tap_clear_scheduled = false;
        g_avcf.overlap_taps_attached_scheduled = false;

        active_item = g_avcf.retained_active_item_a;
        active_defer = g_avcf.deferred_tap_clear_active;
        active_had_tap = g_avcf.overlap_taps_attached_active;
        g_avcf.retained_active_item_a = nullptr;
        g_avcf.deferred_tap_clear_active = false;
        g_avcf.overlap_taps_attached_active = false;
        g_avcf.scheduled_locked_item_a = nullptr;

        item_b_ret = g_avcf.retained_active_item_b;
        tap_a = g_avcf.active_tap_a;
        tap_b = g_avcf.active_tap_b;
        g_avcf.retained_active_item_b = nullptr;
        g_avcf.active_tap_a = nullptr;
        g_avcf.active_tap_b = nullptr;
        if (item_b_ret && g_avcf.apple_default_tap && g_avcf.syms.cf_retain) {
            restore_apple_tap = const_cast<void*>(g_avcf.syms.cf_retain(g_avcf.apple_default_tap));
        }
    }

    if (item_b_ret) {
        call_orig_set_audio_tap(item_b_ret, restore_apple_tap);
        if (g_avcf.syms.cf_release) {
            g_avcf.syms.cf_release(item_b_ret);
        }
    }
    if (restore_apple_tap && g_avcf.syms.cf_release) {
        g_avcf.syms.cf_release(restore_apple_tap);
    }

    if (active_item) {
        release_overlap_item_and_deferred_tap(active_item, active_defer || active_had_tap, reason);
    }
    if (sched_item) {
        const bool apply_tap = (sched_defer || sched_had_tap) &&
                               !(sched_item == active_item && (active_defer || active_had_tap));
        release_overlap_item_and_deferred_tap(sched_item, apply_tap, reason);
    }
    if (tap_a && g_avcf.syms.cf_release) g_avcf.syms.cf_release(tap_a);
    if (tap_b && g_avcf.syms.cf_release) g_avcf.syms.cf_release(tap_b);
}

// ============================================================================
// x64 IAT Hook Callbacks (exact verified AVFoundationCF.dll Win64 ABI)
// ============================================================================

void* hooked_queue_player_create(void* allocator, void* items_cfarray, void* options_cfdict, void* arg4) {
    const auto orig = reinterpret_cast<AvcfResolvedSymbols::QueuePlayerCreateFn>(
        g_avcf.orig_queue_player_create.load(std::memory_order_acquire));

    const bool active = g_avcf.hook_active.load(std::memory_order_acquire);
    void* effective_options = options_cfdict;
    void* owned_mut_options = nullptr;
    bool injected_overlap_opt = false;

    std::string orig_keys_str = "n/a";
    std::string overlap_opt_str = "n/a";

    if (active) {
        orig_keys_str = options_cfdict ? describe_cfdict_keys(options_cfdict) : "null";
        if (options_cfdict && g_avcf.syms.opt_key_supports_overlap_ptr &&
            g_avcf.syms.cf_dict_contains_key && g_avcf.syms.cf_dict_get_value) {
            const void* key = *g_avcf.syms.opt_key_supports_overlap_ptr;
            if (key) {
                const bool present = g_avcf.syms.cf_dict_contains_key(options_cfdict, key) != 0u;
                if (present) {
                    g_avcf.supports_overlap_option_seen.store(true, std::memory_order_relaxed);
                    const void* val = g_avcf.syms.cf_dict_get_value(options_cfdict, key);
                    if (val && g_avcf.cf_get_type_id && g_avcf.cf_boolean_get_type_id &&
                        g_avcf.syms.cf_boolean_get_value &&
                        g_avcf.cf_get_type_id(val) == g_avcf.cf_boolean_get_type_id()) {
                        overlap_opt_str = (g_avcf.syms.cf_boolean_get_value(val) != 0u) ? "true" : "false";
                    } else {
                        overlap_opt_str = "present(" + format_ptr(val) + ")";
                    }
                } else {
                    overlap_opt_str = "absent";
                }
            }
        }

        // When AutoMix is enabled, ensure SupportsAdvanceTimeForOverlappedPlayback = kCFBooleanTrue
        // on a temporary mutable dictionary copy (released right after orig returns).
        if (g_avcf.force_overlap_option.load(std::memory_order_acquire) &&
            overlap_opt_str != "true" &&
            g_avcf.syms.opt_key_supports_overlap_ptr && g_avcf.syms.cf_boolean_true_ptr &&
            g_avcf.syms.cf_dict_set_value && g_avcf.syms.cf_release) {
            const void* key = *g_avcf.syms.opt_key_supports_overlap_ptr;
            const void* cf_true = *g_avcf.syms.cf_boolean_true_ptr;
            if (key && cf_true) {
                if (options_cfdict && g_avcf.syms.cf_dict_create_mutable_copy) {
                    owned_mut_options = g_avcf.syms.cf_dict_create_mutable_copy(nullptr, 0, options_cfdict);
                } else if (!options_cfdict && g_avcf.syms.cf_dict_create_mutable &&
                           g_avcf.syms.cf_dict_key_callbacks && g_avcf.syms.cf_dict_value_callbacks) {
                    owned_mut_options = g_avcf.syms.cf_dict_create_mutable(
                        nullptr, 0, g_avcf.syms.cf_dict_key_callbacks, g_avcf.syms.cf_dict_value_callbacks);
                }
                if (owned_mut_options) {
                    g_avcf.syms.cf_dict_set_value(owned_mut_options, key, cf_true);
                    effective_options = owned_mut_options;
                    injected_overlap_opt = true;
                }
            }
        }
    }

    void* player = orig ? orig(allocator, items_cfarray, effective_options, arg4) : nullptr;

    if (owned_mut_options && g_avcf.syms.cf_release) {
        g_avcf.syms.cf_release(owned_mut_options);
    }

    if (active) {
        g_avcf.hook_event_count.fetch_add(1u, std::memory_order_relaxed);
        if (player) {
            set_retained_queue_player(player);
            if (!g_avcf.has_seen_player_volume.load(std::memory_order_acquire) && g_avcf.syms.player_get_volume) {
                const float init_vol = g_avcf.syms.player_get_volume(player);
                if (std::isfinite(init_vol) && init_vol >= 0.0f && init_vol <= 1.0f) {
                    g_avcf.last_player_volume.store(init_vol, std::memory_order_relaxed);
                    g_avcf.has_seen_player_volume.store(true, std::memory_order_release);
                }
            }
            g_avcf.volume_reassert_pending.store(true, std::memory_order_release);
        }

        std::intptr_t initial_items = 0;
        void* first_item = nullptr;
        if (items_cfarray && g_avcf.syms.cf_array_get_count) {
            initial_items = g_avcf.syms.cf_array_get_count(items_cfarray);
            if (initial_items > 0 && g_avcf.syms.cf_array_get_value_at_index) {
                first_item = const_cast<void*>(g_avcf.syms.cf_array_get_value_at_index(items_cfarray, 0));
            }
        }

        const std::uint32_t depth = query_queue_depth(player);
        g_avcf.queue_depth.store(depth, std::memory_order_relaxed);

        std::ostringstream oss;
        oss << "HOOK AVCFQueuePlayerCreateWithPlayerItemsAndOptions player=" << format_ptr(player)
            << " items_in=" << initial_items
            << " queue_depth=" << depth
            << " options=" << format_ptr(options_cfdict)
            << " orig_keys=" << orig_keys_str
            << " SupportsOverlap=" << overlap_opt_str
            << (injected_overlap_opt ? " (FORCED_TRUE)" : "");
        if (first_item) {
            oss << " item0=" << format_ptr(first_item) << " [" << describe_item_times(first_item) << "]";
        }
        g_avcf.logger.enqueue(oss.str());
    }
    return player;
}

std::int32_t hooked_queue_player_insert_item(void* queue_player, void* item, void* after_item) {
    const auto orig = reinterpret_cast<AvcfResolvedSymbols::QueuePlayerInsertItemFn>(
        g_avcf.orig_queue_player_insert_item.load(std::memory_order_acquire));
    const bool active = g_avcf.hook_active.load(std::memory_order_acquire);

    // Layer 1 Zero-Cut Preventive Rate-Edge:
    // On Apple Music Windows 1.1795+, inserting a lead item into an empty queue while player rate is
    // ALREADY 1.0 causes CoreMedia's WMF audio gate to start muted (no 0 -> 1 rising edge).
    // Dropping rate to 0.0 BEFORE InsertItem (when queue is empty: 0 ms of audio interrupted!) and
    // restoring saved_rate right AFTER InsertItem delivers a clean 0 -> 1 edge before TAP_PREPARE.
    bool conditioned_rate_edge = false;
    float conditioned_saved_rate = 0.0f;
    if (active && queue_player && after_item == nullptr &&
        g_avcf.active_overlap_start_tick_ms.load(std::memory_order_acquire) == 0u) {
        const std::uint32_t pre_depth = query_queue_depth(queue_player);
        if (pre_depth == 0u) {
            float cur_r = g_avcf.last_player_rate.load(std::memory_order_relaxed);
            if (g_avcf.syms.player_get_rate) {
                const float live_r = g_avcf.syms.player_get_rate(queue_player);
                if (std::isfinite(live_r) && live_r >= 0.0f && live_r <= 4.0f) {
                    cur_r = live_r;
                }
            }
            const auto orig_set_rate = reinterpret_cast<AvcfResolvedSymbols::PlayerSetRateFn>(
                g_avcf.orig_player_set_rate.load(std::memory_order_acquire));
            if (orig_set_rate && cur_r > 0.01f) {
                orig_set_rate(queue_player, 0.0f);
                conditioned_rate_edge = true;
                conditioned_saved_rate = cur_r;
            }
        }
    }

    const std::int32_t status = orig ? orig(queue_player, item, after_item) : -1;

    if (conditioned_rate_edge && queue_player) {
        const auto orig_set_rate = reinterpret_cast<AvcfResolvedSymbols::PlayerSetRateFn>(
            g_avcf.orig_player_set_rate.load(std::memory_order_acquire));
        if (orig_set_rate) {
            orig_set_rate(queue_player, conditioned_saved_rate);
            g_avcf.last_player_rate.store(conditioned_saved_rate, std::memory_order_relaxed);
        }
    }

    if (active) {
        g_avcf.hook_event_count.fetch_add(1u, std::memory_order_relaxed);
        if (queue_player) {
            set_retained_queue_player(queue_player);
        }
        const std::uint32_t depth = query_queue_depth(queue_player);
        g_avcf.queue_depth.store(depth, std::memory_order_relaxed);
        if (depth == 1u) {
            const std::uint64_t now_tick = GetTickCount64();
            g_avcf.lead_item_ever_audible.store(false, std::memory_order_release);
            g_avcf.lead_tap_prepare_tick_ms.store(0u, std::memory_order_relaxed);
            g_avcf.lead_tap_first_process_tick_ms.store(0u, std::memory_order_relaxed);
            g_avcf.lead_tap_last_audible_tick_ms.store(0u, std::memory_order_relaxed);
            g_avcf.lead_tap_last_peak.store(0.0f, std::memory_order_relaxed);
            g_avcf.lead_item_insert_tick_ms.store(now_tick, std::memory_order_release);
            g_avcf.lead_item_gen.fetch_add(1u, std::memory_order_acq_rel);
            g_avcf.volume_reassert_pending.store(true, std::memory_order_release);
        }
        const int can_ov = (depth >= 2u) ? query_can_overlap_pair(queue_player) : -1;
        const int supp_ov = query_supports_overlap(queue_player);

        std::ostringstream oss;
        oss << "HOOK AVCFQueuePlayerInsertItem player=" << format_ptr(queue_player)
            << " item=" << format_ptr(item)
            << " after=" << format_ptr(after_item)
            << " status=" << status
            << " queue_depth=" << depth
            << " supports_ov=" << supp_ov
            << " can_overlap=" << can_ov;
        if (conditioned_rate_edge) {
            oss << " PREVENT_SILENT_START_RATE_EDGE=" << std::fixed << std::setprecision(2) << conditioned_saved_rate;
        }
        if (item) {
            oss << " [" << describe_item_times(item) << "]";
        }
        g_avcf.logger.enqueue(oss.str());
    }
    return status;
}

void hooked_queue_player_advance_to_next(void* queue_player) {
    const bool active = g_avcf.hook_active.load(std::memory_order_acquire);
    void* before_item = active ? copy_current_item_retained(queue_player) : nullptr;

    // If user manually skips to the next song while an overlap was active or pre-armed,
    // disarm BOTH outgoing and incoming taps BEFORE advancing so the next song starts at
    // clean 100% PassThrough volume from frame 0 (never stuck in a low-volume IncomingB fade-in!).
    if (active && queue_player) {
        if (before_item) {
            if (TapFadeContext* ctx_a = lookup_tap_context_for_item(before_item)) {
                ctx_a->disarm();
            }
            disarm_next_item_tap(queue_player, before_item);
        }
        if (g_avcf.active_overlap_start_tick_ms.load(std::memory_order_acquire) != 0u) {
            finalize_active_overlap("advance_to_next");
        } else if (g_avcf.scheduled_item_a.load(std::memory_order_acquire) != nullptr) {
            set_retained_scheduled_item_a(nullptr);
            g_avcf.scheduled_adv_ts_sec.store(0.0, std::memory_order_relaxed);
            g_avcf.scheduled_blend_sec.store(0.0, std::memory_order_relaxed);
            g_avcf.isolated_taps_handling_overlap.store(false, std::memory_order_release);
            clear_prearm_deglitch_window();
        }
    }

    const auto orig = reinterpret_cast<AvcfResolvedSymbols::QueuePlayerAdvanceToNextItemFn>(
        g_avcf.orig_queue_player_advance_to_next.load(std::memory_order_acquire));
    if (orig) {
        orig(queue_player);
    }

    if (active) {
        g_avcf.hook_event_count.fetch_add(1u, std::memory_order_relaxed);
        if (queue_player) {
            set_retained_queue_player(queue_player);
        }
        void* after_item = copy_current_item_retained(queue_player);
        if (after_item) {
            if (TapFadeContext* ctx_after = lookup_tap_context_for_item(after_item)) {
                if (ctx_after->mode.load(std::memory_order_acquire) != 0u) {
                    ctx_after->disarm();
                }
            }
        }
        g_avcf.volume_reassert_pending.store(true, std::memory_order_release);
        if (after_item != nullptr) {
            const std::uint64_t now_tick = GetTickCount64();
            g_avcf.lead_item_ever_audible.store(false, std::memory_order_release);
            g_avcf.lead_tap_prepare_tick_ms.store(0u, std::memory_order_relaxed);
            g_avcf.lead_tap_first_process_tick_ms.store(0u, std::memory_order_relaxed);
            g_avcf.lead_tap_last_audible_tick_ms.store(0u, std::memory_order_relaxed);
            g_avcf.lead_tap_last_peak.store(0.0f, std::memory_order_relaxed);
            g_avcf.lead_item_insert_tick_ms.store(now_tick, std::memory_order_release);
            g_avcf.lead_item_gen.fetch_add(1u, std::memory_order_acq_rel);
        }
        const std::uint32_t depth = query_queue_depth(queue_player);
        g_avcf.queue_depth.store(depth, std::memory_order_relaxed);

        std::ostringstream oss;
        oss << "HOOK AVCFQueuePlayerAdvanceToNextItem player=" << format_ptr(queue_player)
            << " before=" << format_ptr(before_item)
            << " after=" << format_ptr(after_item)
            << " queue_depth=" << depth;
        if (after_item) {
            oss << " [" << describe_item_times(after_item) << "]";
        }
        g_avcf.logger.enqueue(oss.str());

        if (after_item && g_avcf.syms.cf_release) {
            g_avcf.syms.cf_release(after_item);
        }
    }

    if (before_item && g_avcf.syms.cf_release) {
        g_avcf.syms.cf_release(before_item);
    }
}

std::int32_t hooked_queue_player_remove_item(void* queue_player, void* item) {
    const auto orig = reinterpret_cast<AvcfResolvedSymbols::QueuePlayerRemoveItemFn>(
        g_avcf.orig_queue_player_remove_item.load(std::memory_order_acquire));
    const bool active = g_avcf.hook_active.load(std::memory_order_acquire);

    if (active && item != nullptr) {
        bool is_active_a = false;
        bool is_sched_a = false;
        {
            std::scoped_lock lk(g_avcf.overlap_state_mu);
            is_active_a = (item == g_avcf.retained_active_item_a);
            is_sched_a = (item == g_avcf.retained_scheduled_item_a);
        }

        bool suppress_remove = is_active_a;
        if (!suppress_remove && is_sched_a) {
            void* cur_item = copy_current_item_retained(queue_player);
            if (cur_item && cur_item != item) {
                suppress_remove = true;
            }
            if (cur_item && g_avcf.syms.cf_release) {
                g_avcf.syms.cf_release(cur_item);
            }
            if (!suppress_remove && g_avcf.syms.item_get_current_time) {
                const CMTime cur_cm = g_avcf.syms.item_get_current_time(item);
                const double adv_ts = g_avcf.scheduled_adv_ts_sec.load(std::memory_order_relaxed);
                if (cmtime_is_numeric(cur_cm) && adv_ts > 0.0) {
                    const double cur_sec = cmtime_to_seconds(cur_cm);
                    if (std::isfinite(cur_sec) && cur_sec >= adv_ts - 1.5) {
                        suppress_remove = true;
                    }
                }
            }
        }

        if (suppress_remove) {
            g_avcf.hook_event_count.fetch_add(1u, std::memory_order_relaxed);
            std::ostringstream oss;
            oss << "HOOK AVCFQueuePlayerRemoveItem player=" << format_ptr(queue_player)
                << " item=" << format_ptr(item)
                << " (SUPPRESSED_ACTIVE_ITEM_A) [" << describe_item_times(item) << "]";
            g_avcf.logger.enqueue(oss.str());
            return 0;
        }
    }

    const std::int32_t status = orig ? orig(queue_player, item) : -1;

    if (active) {
        g_avcf.hook_event_count.fetch_add(1u, std::memory_order_relaxed);
        const std::uint32_t depth = query_queue_depth(queue_player);
        g_avcf.queue_depth.store(depth, std::memory_order_relaxed);

        // If Up Next was removed (e.g. user pressed Shuffle) during the brief JIT-armed window
        // before overlap actually started, immediately disarm advanceTime back to kCMTimeInvalid
        // so FigPlayerOverlap never thrashes the live WASAPI audio client!
        if (g_avcf.active_overlap_start_tick_ms.load(std::memory_order_acquire) == 0u) {
            void* sched_to_disarm = nullptr;
            {
                std::scoped_lock lk(g_avcf.overlap_state_mu);
                if (g_avcf.retained_scheduled_item_a != nullptr &&
                    g_avcf.retained_scheduled_item_a != item &&
                    g_avcf.syms.cf_retain) {
                    sched_to_disarm = const_cast<void*>(g_avcf.syms.cf_retain(g_avcf.retained_scheduled_item_a));
                }
            }
            if (sched_to_disarm) {
                if (g_avcf.syms.item_set_advance_time_for_overlap) {
                    const CMTime kInvalid{};
                    g_avcf.syms.item_set_advance_time_for_overlap(sched_to_disarm, kInvalid);
                }
                if (TapFadeContext* ctx_a = lookup_tap_context_for_item(sched_to_disarm)) {
                    ctx_a->disarm();
                }
                if (TapFadeContext* ctx_rm = lookup_tap_context_for_item(item)) {
                    ctx_rm->disarm();
                }
                disarm_next_item_tap(queue_player, sched_to_disarm);
                g_avcf.isolated_taps_handling_overlap.store(false, std::memory_order_release);
                clear_prearm_deglitch_window();
                set_retained_scheduled_item_a(nullptr);
                g_avcf.scheduled_adv_ts_sec.store(0.0, std::memory_order_relaxed);
                g_avcf.scheduled_blend_sec.store(0.0, std::memory_order_relaxed);
                g_avcf.logger.enqueue("CTRL jit_disarmed_on_queue_remove itemA=" + format_ptr(sched_to_disarm) +
                                      " removed=" + format_ptr(item));
                if (g_avcf.syms.cf_release) {
                    g_avcf.syms.cf_release(sched_to_disarm);
                }
            }
        }

        std::ostringstream oss;
        oss << "HOOK AVCFQueuePlayerRemoveItem player=" << format_ptr(queue_player)
            << " item=" << format_ptr(item)
            << " status=" << status
            << " queue_depth=" << depth;
        if (item) {
            oss << " [" << describe_item_times(item) << "]";
        }
        g_avcf.logger.enqueue(oss.str());
    }
    return status;
}

void hooked_queue_player_remove_all_items(void* queue_player) {
    const bool active = g_avcf.hook_active.load(std::memory_order_acquire);
    if (active) {
        // Disarm any active/scheduled overlap taps cleanly BEFORE tearing down the queue so
        // stale overlap flags or IncomingB fade-ins never leak into the next song/playlist.
        release_all_overlap_items("remove_all_items");
        // Detach our retained reference BEFORE Apple tears down or replaces this AVCFQueuePlayer
        // (eliminates UAF in AVCFQueuePlayerCopyCurrentItems when old player is destroyed!).
        // If Apple reuses the same player for a new playlist, hooked_queue_player_insert_item re-adopts it.
        clear_retained_queue_player_if_matches(queue_player);
    }

    const auto orig = reinterpret_cast<AvcfResolvedSymbols::QueuePlayerRemoveAllItemsFn>(
        g_avcf.orig_queue_player_remove_all_items.load(std::memory_order_acquire));
    if (orig) {
        orig(queue_player);
    }

    if (active) {
        g_avcf.hook_event_count.fetch_add(1u, std::memory_order_relaxed);
        g_avcf.queue_depth.store(0u, std::memory_order_relaxed);
        g_avcf.pending_jit_active.store(false, std::memory_order_release);
        g_avcf.pending_jit_overlap_sec.store(0.0, std::memory_order_relaxed);
        g_avcf.pending_jit_cue_in_sec.store(0.0, std::memory_order_relaxed);
        g_avcf.logger.enqueue("HOOK AVCFQueuePlayerRemoveAllItems player=" + format_ptr(queue_player));
        // Full queue teardown (e.g. user switched album/playlist): release retained overlap items cleanly.
        release_all_overlap_items("remove_all_items");
    }
}

void hooked_item_set_audio_tap(void* item, void* tap_processor) {
    const auto orig = reinterpret_cast<AvcfResolvedSymbols::PlayerItemSetAudioTapProcessorFn>(
        g_avcf.orig_item_set_audio_tap.load(std::memory_order_acquire));
    const bool active = g_avcf.hook_active.load(std::memory_order_acquire);

    // Record Apple's own default ITMTAudioProcessingTap pointer once (retained).
    // When AutoMix is ON, replace Apple's shared tap with a dedicated isolated per-item
    // PassThrough MTAudioProcessingTap BEFORE AVCFQueuePlayerInsertItem so WMF binds OUR tap
    // at item prepare time (100% bit-exact pass-through during normal playback; atomic fade
    // trigger during overlap — ZERO shared Apple tap state corruption!).
    if (active && tap_processor != nullptr && !is_our_fade_tap(tap_processor)) {
        void* old_default = nullptr;
        {
            std::scoped_lock lk(g_avcf.overlap_state_mu);
            if (g_avcf.apple_default_tap != tap_processor && g_avcf.syms.cf_retain) {
                old_default = g_avcf.apple_default_tap;
                g_avcf.apple_default_tap = const_cast<void*>(g_avcf.syms.cf_retain(tap_processor));
            }
            if (item != nullptr && item == g_avcf.retained_active_item_b && g_avcf.active_tap_b != nullptr) {
                g_avcf.logger.enqueue("HOOK AVCFPlayerItemSetAudioTapProcessor item=" + format_ptr(item) +
                                      " tap=" + format_ptr(tap_processor) + " (PRESERVED_ITEM_B_FADE_TAP)");
                if (old_default && g_avcf.syms.cf_release) g_avcf.syms.cf_release(old_default);
                return;
            }
        }
        if (old_default && g_avcf.syms.cf_release) {
            g_avcf.syms.cf_release(old_default);
        }

        if (item != nullptr && g_avcf.force_overlap_option.load(std::memory_order_acquire) &&
            g_avcf.syms.can_audio_tap() && g_avcf.syms.cf_release) {
            betteram::core::TapTransitionConfig idle_cfg{};
            idle_cfg.role = betteram::core::DeckRole::PassThrough;
            idle_cfg.archetype = betteram::core::TapTransitionArchetype::PassThrough;
            void* isolated_tap = create_fade_audio_tap(idle_cfg, "isolated_item");
            if (isolated_tap) {
                bind_tap_to_item(isolated_tap, item);
                if (orig) {
                    orig(item, isolated_tap);
                }
                // AVCFPlayerItemSetAudioTapProcessor retains isolated_tap (verified at 0x18005F176),
                // so releasing our local ref hands exact ownership to the player item (zero leaks!).
                g_avcf.syms.cf_release(isolated_tap);

                g_avcf.hook_event_count.fetch_add(1u, std::memory_order_relaxed);
                g_avcf.apple_called_set_audio_tap.store(true, std::memory_order_release);
                std::ostringstream oss;
                oss << "HOOK AVCFPlayerItemSetAudioTapProcessor item=" << format_ptr(item)
                    << " orig_tap=" << format_ptr(tap_processor)
                    << " -> ISOLATED_PER_ITEM_TAP=" << format_ptr(isolated_tap)
                    << " [" << describe_item_times(item) << "]";
                g_avcf.logger.enqueue(oss.str());
                return;
            }
        }
    }

    // When itemA reaches adv_ts and fires StoppedBeingCurrent, AMPLibraryAgent calls
    // AVCFPlayerItemSetAudioTapProcessor(itemA, nullptr).
    // NEVER leave Apple's shared tap running on itemA concurrently with itemB!
    // Instead, keep our isolated per-item fade-out tap on itemA (attaching it immediately if
    // pre-overlap attachment hadn't fired yet) and suppress nullptr until OVERLAP_COMPLETE.
    if (active && item != nullptr && tap_processor == nullptr) {
        bool matches_active = false;
        bool matches_sched = false;
        bool already_has_isolated_tap = false;
        {
            std::scoped_lock lk(g_avcf.overlap_state_mu);
            matches_active = (item == g_avcf.retained_active_item_a);
            matches_sched = (item == g_avcf.retained_scheduled_item_a);
            if (matches_active) {
                g_avcf.deferred_tap_clear_active = true;
                already_has_isolated_tap = g_avcf.overlap_taps_attached_active;
            } else if (matches_sched) {
                already_has_isolated_tap = g_avcf.overlap_taps_attached_scheduled;
            }
        }

        bool defer_clear = matches_active;
        if (!defer_clear && matches_sched) {
            bool near_or_past_adv = false;
            CfGuard player_guard(copy_active_queue_player_retained());
            void* cur_item = copy_current_item_retained(player_guard.ptr);
            if (cur_item && cur_item != item) {
                near_or_past_adv = true;
            }
            if (cur_item && g_avcf.syms.cf_release) {
                g_avcf.syms.cf_release(cur_item);
            }
            if (!near_or_past_adv && g_avcf.syms.item_get_current_time) {
                const CMTime cur_cm = g_avcf.syms.item_get_current_time(item);
                const double adv_ts = g_avcf.scheduled_adv_ts_sec.load(std::memory_order_relaxed);
                if (cmtime_is_numeric(cur_cm) && adv_ts > 0.0) {
                    const double cur_sec = cmtime_to_seconds(cur_cm);
                    if (std::isfinite(cur_sec) && cur_sec >= adv_ts - 1.5) {
                        near_or_past_adv = true;
                    }
                }
            }

            if (near_or_past_adv) {
                std::scoped_lock lk(g_avcf.overlap_state_mu);
                if (item == g_avcf.retained_active_item_a) {
                    g_avcf.deferred_tap_clear_active = true;
                    already_has_isolated_tap = g_avcf.overlap_taps_attached_active;
                    defer_clear = true;
                } else if (item == g_avcf.retained_scheduled_item_a) {
                    g_avcf.deferred_tap_clear_scheduled = true;
                    already_has_isolated_tap = g_avcf.overlap_taps_attached_scheduled;
                    defer_clear = true;
                }
            }
        }

        if (defer_clear) {
            if (!already_has_isolated_tap) {
                // Emergency late attachment so itemA NEVER shares Apple's tap with itemB!
                CfGuard player_guard(copy_active_queue_player_retained());
                const double blend = std::clamp(g_avcf.scheduled_blend_sec.load(std::memory_order_relaxed), 1.0, 24.0);
                attach_isolated_overlap_taps(player_guard.ptr, item, 0.0, blend, "late_tap_clear_intercept");
            }
            g_avcf.hook_event_count.fetch_add(1u, std::memory_order_relaxed);
            g_avcf.apple_called_set_audio_tap.store(true, std::memory_order_release);

            std::ostringstream oss;
            oss << "HOOK AVCFPlayerItemSetAudioTapProcessor item=" << format_ptr(item)
                << " tap=0x0 (KEPT_ISOLATED_FADE_TAP) [" << describe_item_times(item) << "]";
            g_avcf.logger.enqueue(oss.str());
            return;
        }
    }

    if (orig) {
        orig(item, tap_processor);
    }

    if (active) {
        g_avcf.hook_event_count.fetch_add(1u, std::memory_order_relaxed);
        g_avcf.apple_called_set_audio_tap.store(true, std::memory_order_release);

        std::ostringstream oss;
        oss << "HOOK AVCFPlayerItemSetAudioTapProcessor item=" << format_ptr(item)
            << " tap=" << format_ptr(tap_processor)
            << (tap_processor ? " (APPLE_ATTACHED_TAP!)" : " (cleared)");
        if (item) {
            oss << " [" << describe_item_times(item) << "]";
        }
        g_avcf.logger.enqueue(oss.str());
    }
}

void hooked_item_set_forward_end_time(void* item, CMTime end_time) {
    const auto orig = reinterpret_cast<AvcfResolvedSymbols::PlayerItemSetForwardPlaybackEndTimeFn>(
        g_avcf.orig_item_set_forward_end_time.load(std::memory_order_acquire));
    if (orig) {
        orig(item, end_time);
    }

    if (g_avcf.hook_active.load(std::memory_order_acquire)) {
        g_avcf.hook_event_count.fetch_add(1u, std::memory_order_relaxed);

        std::ostringstream oss;
        oss << "HOOK AVCFPlayerItemSetForwardPlaybackEndTime item=" << format_ptr(item)
            << " end=" << format_cmtime(end_time);
        if (item) {
            oss << " [" << describe_item_times(item) << "]";
        }
        g_avcf.logger.enqueue(oss.str());
    }
}

void hooked_player_set_rate(void* player, float rate) {
    const auto orig = reinterpret_cast<AvcfResolvedSymbols::PlayerSetRateFn>(
        g_avcf.orig_player_set_rate.load(std::memory_order_acquire));
    const bool active = g_avcf.hook_active.load(std::memory_order_acquire);
    const bool overlap_active =
        active && (g_avcf.active_overlap_start_tick_ms.load(std::memory_order_acquire) != 0u);

    // CoreMedia!playeroverlap_SetRateCommon (0x1802051e1) unconditionally cancels outroItem
    // on ANY AVCFPlayerSetRate call while outroItem != nullptr!
    // Suppress redundant non-pause SetRate calls (e.g. SetRate(1.0) when already playing at 1.0)
    // during an active overlap, while always allowing rate == 0.0 (user pause) through.
    if (overlap_active && rate > 0.01f &&
        std::abs(rate - g_avcf.last_player_rate.load(std::memory_order_relaxed)) < 0.01f) {
        g_avcf.hook_event_count.fetch_add(1u, std::memory_order_relaxed);
        std::ostringstream oss;
        oss << "HOOK AVCFPlayerSetRate player=" << format_ptr(player)
            << " rate=" << std::fixed << std::setprecision(3) << rate
            << " (SUPPRESSED_REDUNDANT_DURING_OVERLAP)";
        g_avcf.logger.enqueue(oss.str());
        return;
    }

    if (orig) {
        orig(player, rate);
    }

    if (active) {
        g_avcf.hook_event_count.fetch_add(1u, std::memory_order_relaxed);
        g_avcf.last_player_rate.store(rate, std::memory_order_relaxed);

        // AVCFPlayerSetRate takes base AVCFPlayerRef; verify CFTypeID == AVCFQueuePlayerGetTypeID()
        // before adopting into active_queue_player or calling AVCFQueuePlayerCopyCurrentItems.
        const bool is_queue_player =
            player != nullptr && g_avcf.cf_get_type_id != nullptr &&
            g_avcf.syms.queue_player_get_type_id != nullptr &&
            (g_avcf.cf_get_type_id(player) == g_avcf.syms.queue_player_get_type_id());

        void* cur_item = copy_current_item_retained(player);
        const std::uint32_t depth = is_queue_player ? query_queue_depth(player) : 0u;
        if (is_queue_player && depth > 0u) {
            g_avcf.queue_depth.store(depth, std::memory_order_relaxed);
            adopt_queue_player_if_null(player);
        }

        std::ostringstream oss;
        oss << "HOOK AVCFPlayerSetRate player=" << format_ptr(player)
            << " is_queue=" << (is_queue_player ? "1" : "0")
            << " rate=" << std::fixed << std::setprecision(3) << rate
            << " queue_depth=" << depth
            << " cur_item=" << format_ptr(cur_item);
        if (overlap_active) {
            oss << " during_active_overlap=1";
        }
        if (cur_item) {
            oss << " [" << describe_item_times(cur_item) << "]";
        }
        g_avcf.logger.enqueue(oss.str());

        if (cur_item && g_avcf.syms.cf_release) {
            g_avcf.syms.cf_release(cur_item);
        }

        if (overlap_active && rate <= 0.01f) {
            finalize_active_overlap("paused");
        }
    }
}

void hooked_player_set_volume(void* player, float volume) {
    const auto orig = reinterpret_cast<AvcfResolvedSymbols::PlayerSetVolumeFn>(
        g_avcf.orig_player_set_volume.load(std::memory_order_acquire));
    if (orig) {
        orig(player, volume);
    }

    if (g_avcf.hook_active.load(std::memory_order_acquire) && std::isfinite(volume)) {
        const float clamped = std::clamp(volume, 0.0f, 1.0f);
        g_avcf.last_player_volume.store(clamped, std::memory_order_relaxed);
        g_avcf.has_seen_player_volume.store(true, std::memory_order_release);
        g_avcf.hook_event_count.fetch_add(1u, std::memory_order_relaxed);

        std::ostringstream oss;
        oss << "HOOK AVCFPlayerSetVolume player=" << format_ptr(player)
            << " vol=" << std::fixed << std::setprecision(4) << clamped;
        g_avcf.logger.enqueue(oss.str());
    }
}

// ============================================================================
// Dynamic export resolution & x64 PE IAT patching
// ============================================================================

void resolve_all_symbols(HMODULE avcf_mod, HMODULE cm_mod, HMODULE cf_mod) noexcept {
    AvcfResolvedSymbols s{};

    // AVFoundationCF.dll
    s.queue_player_get_type_id = resolve_proc<AvcfResolvedSymbols::QueuePlayerGetTypeIDFn>(
        avcf_mod, "AVCFQueuePlayerGetTypeID");
    s.queue_player_create = resolve_proc<AvcfResolvedSymbols::QueuePlayerCreateFn>(
        avcf_mod, "AVCFQueuePlayerCreateWithPlayerItemsAndOptions");
    s.queue_player_insert_item = resolve_proc<AvcfResolvedSymbols::QueuePlayerInsertItemFn>(
        avcf_mod, "AVCFQueuePlayerInsertItem");
    s.queue_player_remove_item = resolve_proc<AvcfResolvedSymbols::QueuePlayerRemoveItemFn>(
        avcf_mod, "AVCFQueuePlayerRemoveItem");
    s.queue_player_remove_all_items = resolve_proc<AvcfResolvedSymbols::QueuePlayerRemoveAllItemsFn>(
        avcf_mod, "AVCFQueuePlayerRemoveAllItems");
    s.queue_player_advance_to_next = resolve_proc<AvcfResolvedSymbols::QueuePlayerAdvanceToNextItemFn>(
        avcf_mod, "AVCFQueuePlayerAdvanceToNextItem");
    s.queue_player_copy_current_items = resolve_proc<AvcfResolvedSymbols::QueuePlayerCopyCurrentItemsFn>(
        avcf_mod, "AVCFQueuePlayerCopyCurrentItems");
    s.player_copy_current_item = resolve_proc<AvcfResolvedSymbols::PlayerCopyCurrentItemFn>(
        avcf_mod, "AVCFPlayerCopyCurrentItem");
    s.player_set_rate = resolve_proc<AvcfResolvedSymbols::PlayerSetRateFn>(
        avcf_mod, "AVCFPlayerSetRate");
    s.player_get_rate = resolve_proc<AvcfResolvedSymbols::PlayerGetRateFn>(
        avcf_mod, "AVCFPlayerGetRate");
    s.player_set_volume = resolve_proc<AvcfResolvedSymbols::PlayerSetVolumeFn>(
        avcf_mod, "AVCFPlayerSetVolume");
    s.player_get_volume = resolve_proc<AvcfResolvedSymbols::PlayerGetVolumeFn>(
        avcf_mod, "AVCFPlayerGetVolume");
    s.player_can_overlap_between_items = resolve_proc<AvcfResolvedSymbols::PlayerCanOverlapBetweenItemsFn>(
        avcf_mod, "AVCFPlayerCanOverlapPlaybackBetweenPlayerItems");
    s.player_get_supports_advance_time = resolve_proc<AvcfResolvedSymbols::PlayerGetSupportsAdvanceTimeFn>(
        avcf_mod, "AVCFPlayerGetSupportsAdvanceTimeForOverlappedPlayback");
    s.item_get_asset = resolve_proc<AvcfResolvedSymbols::PlayerItemGetAssetFn>(
        avcf_mod, "AVCFPlayerItemGetAsset");
    s.item_copy_tracks = resolve_proc<AvcfResolvedSymbols::PlayerItemCopyTracksFn>(
        avcf_mod, "AVCFPlayerItemCopyTracks");
    s.item_track_copy_asset_track = resolve_proc<AvcfResolvedSymbols::PlayerItemTrackCopyAssetTrackFn>(
        avcf_mod, "AVCFPlayerItemTrackCopyAssetTrack");
    s.asset_copy_tracks_with_media_type = resolve_proc<AvcfResolvedSymbols::AssetCopyTracksWithMediaTypeFn>(
        avcf_mod, "AVCFAssetCopyTracksWithMediaType");
    s.asset_copy_common_metadata = resolve_proc<AvcfResolvedSymbols::AssetCopyCommonMetadataFn>(
        avcf_mod, "AVCFAssetCopyCommonMetadata");
    s.asset_copy_available_metadata_formats =
        resolve_proc<AvcfResolvedSymbols::AssetCopyAvailableMetadataFormatsFn>(
            avcf_mod, "AVCFAssetCopyAvailableMetadataFormats");
    s.asset_copy_metadata_for_format = resolve_proc<AvcfResolvedSymbols::AssetCopyMetadataForFormatFn>(
        avcf_mod, "AVCFAssetCopyMetadataForFormat");
    s.url_asset_copy_url = resolve_proc<AvcfResolvedSymbols::URLAssetCopyURLFn>(
        avcf_mod, "AVCFURLAssetCopyURL");
    s.metadata_item_copy_common_key = resolve_proc<AvcfResolvedSymbols::MetadataItemCopyCommonKeyFn>(
        avcf_mod, "AVCFMetadataItemCopyCommonKey");
    s.metadata_item_copy_key = resolve_proc<AvcfResolvedSymbols::MetadataItemCopyKeyFn>(
        avcf_mod, "AVCFMetadataItemCopyKey");
    s.metadata_item_copy_key_space = resolve_proc<AvcfResolvedSymbols::MetadataItemCopyKeySpaceFn>(
        avcf_mod, "AVCFMetadataItemCopyKeySpace");
    s.metadata_item_copy_string_value = resolve_proc<AvcfResolvedSymbols::MetadataItemCopyStringValueFn>(
        avcf_mod, "AVCFMetadataItemCopyStringValue");
    s.metadata_item_copy_number_value = resolve_proc<AvcfResolvedSymbols::MetadataItemCopyNumberValueFn>(
        avcf_mod, "AVCFMetadataItemCopyNumberValue");
    s.item_is_rendering_spatial_audio = resolve_proc<AvcfResolvedSymbols::PlayerItemIsRenderingSpatialAudioFn>(
        avcf_mod, "AVCFPlayerItemIsRenderingSpatialAudio");
    s.player_set_multichannel_strategy = resolve_proc<AvcfResolvedSymbols::PlayerSetMultichannelAudioStrategyFn>(
        avcf_mod, "AVCFPlayerSetMultichannelAudioStrategy");
    s.item_set_audio_tap_processor = resolve_proc<AvcfResolvedSymbols::PlayerItemSetAudioTapProcessorFn>(
        avcf_mod, "AVCFPlayerItemSetAudioTapProcessor");
    s.item_set_forward_playback_end_time = resolve_proc<AvcfResolvedSymbols::PlayerItemSetForwardPlaybackEndTimeFn>(
        avcf_mod, "AVCFPlayerItemSetForwardPlaybackEndTime");
    s.item_set_advance_time_for_overlap =
        resolve_proc<AvcfResolvedSymbols::PlayerItemSetAdvanceTimeForOverlappedPlaybackFn>(
            avcf_mod, "AVCFPlayerItemSetAdvanceTimeForOverlappedPlayback");
    s.item_get_advance_time_for_overlap =
        resolve_proc<AvcfResolvedSymbols::PlayerItemGetAdvanceTimeForOverlappedPlaybackFn>(
            avcf_mod, "AVCFPlayerItemGetAdvanceTimeForOverlappedPlayback");
    s.item_get_duration = resolve_proc<AvcfResolvedSymbols::PlayerItemGetDurationFn>(
        avcf_mod, "AVCFPlayerItemGetDuration");
    s.item_get_current_time = resolve_proc<AvcfResolvedSymbols::PlayerItemGetCurrentTimeFn>(
        avcf_mod, "AVCFPlayerItemGetCurrentTime");
    s.item_seek_to_time_with_tolerance = resolve_proc<AvcfResolvedSymbols::PlayerItemSeekToTimeWithToleranceFn>(
        avcf_mod, "AVCFPlayerItemSeekToTimeWithTolerance");
    s.item_set_audio_mix = resolve_proc<AvcfResolvedSymbols::PlayerItemSetAudioMixFn>(
        avcf_mod, "AVCFPlayerItemSetAudioMix");
    s.audio_mix_create_mutable = resolve_proc<AvcfResolvedSymbols::AudioMixCreateMutableFn>(
        avcf_mod, "AVCFAudioMixCreateMutable");
    s.audio_mix_set_input_parameters = resolve_proc<AvcfResolvedSymbols::AudioMixSetInputParametersFn>(
        avcf_mod, "AVCFAudioMixSetInputParameters");
    s.audio_mix_input_create_with_track =
        resolve_proc<AvcfResolvedSymbols::AudioMixInputParametersCreateMutableWithTrackFn>(
            avcf_mod, "AVCFAudioMixInputParametersCreateMutableWithTrack");
    s.audio_mix_input_create_crossfade =
        resolve_proc<AvcfResolvedSymbols::AudioMixInputParametersCreateMutableForCrossFadeWithTrackFn>(
            avcf_mod, "AVCFAudioMixInputParametersCreateMutableForCrossFadeWithTrack");
    s.audio_mix_input_set_time_pitch_algo =
        resolve_proc<AvcfResolvedSymbols::AudioMixInputParametersSetAudioTimePitchAlgorithmFn>(
            avcf_mod, "AVCFAudioMixInputParametersSetAudioTimePitchAlgorithm");
    s.audio_mix_input_set_volume = resolve_proc<AvcfResolvedSymbols::AudioMixInputParametersSetVolumeFn>(
        avcf_mod, "AVCFAudioMixInputParametersSetVolume");
    s.audio_mix_input_set_volume_ramp = resolve_proc<AvcfResolvedSymbols::AudioMixInputParametersSetVolumeRampFn>(
        avcf_mod, "AVCFAudioMixInputParametersSetVolumeRamp");
    s.audio_mix_input_set_volume_ramp_with_mode =
        resolve_proc<AvcfResolvedSymbols::AudioMixInputParametersSetVolumeRampWithModeFn>(
            avcf_mod, "AVCFAudioMixInputParametersSetVolumeRampWithMode");
    s.opt_key_supports_overlap_ptr = resolve_data<const void* const*>(
        avcf_mod, "AVCFPlayerOptionKey_SupportsAdvanceTimeForOverlappedPlayback");
    s.notif_overlapped_will_begin_ptr = resolve_data<const void* const*>(
        avcf_mod, "AVCFPlayerItemOverlappedPlaybackWillBeginNotification");
    s.meta_common_key_title_ptr = resolve_data<const void* const*>(
        avcf_mod, "AVCFMetadataCommonKeyTitle");
    s.meta_common_key_artist_ptr = resolve_data<const void* const*>(
        avcf_mod, "AVCFMetadataCommonKeyArtist");
    s.meta_common_key_album_ptr = resolve_data<const void* const*>(
        avcf_mod, "AVCFMetadataCommonKeyAlbumName");
    s.meta_common_key_type_ptr = resolve_data<const void* const*>(
        avcf_mod, "AVCFMetadataCommonKeyType");
    s.time_pitch_algo_spectral_ptr = resolve_data<const void* const*>(
        avcf_mod, "AVCFAudioTimePitchAlgorithmSpectral");
    s.media_type_audio_ptr = resolve_data<const void* const*>(
        avcf_mod, "AVCFMediaTypeAudio");
    s.multichannel_strategy_prefer_stereo_ptr = resolve_data<const void* const*>(
        avcf_mod, "AVCFPlayerMultichannelAudioStrategy_PreferStereo");
    s.multichannel_strategy_match_device_ptr = resolve_data<const void* const*>(
        avcf_mod, "AVCFPlayerMultichannelAudioStrategy_MatchMultichannelTrackPreferenceToAudioDevice");

    // CoreMedia.dll
    s.cmtime_make_with_seconds = resolve_proc<AvcfResolvedSymbols::CMTimeMakeWithSecondsFn>(
        cm_mod, "CMTimeMakeWithSeconds");
    s.cmtime_get_seconds = resolve_proc<AvcfResolvedSymbols::CMTimeGetSecondsFn>(
        cm_mod, "CMTimeGetSeconds");
    s.cmtime_make = resolve_proc<AvcfResolvedSymbols::CMTimeMakeFn>(
        cm_mod, "CMTimeMake");
    s.mt_audio_tap_create = resolve_proc<AvcfResolvedSymbols::MTAudioProcessingTapCreateFn>(
        cm_mod, "MTAudioProcessingTapCreate");
    s.mt_audio_tap_get_source_audio = resolve_proc<AvcfResolvedSymbols::MTAudioProcessingTapGetSourceAudioFn>(
        cm_mod, "MTAudioProcessingTapGetSourceAudio");
    if (cm_mod) {
        // Unnamed CoreMedia.dll ordinals imported directly by AMPLibraryAgent.exe:
        // ord 3330 = MTMultitrackAudioProcessingTapCreate, ord 3331 = MTAudioProcessingTapGetTrackSourceAudio.
        s.mt_multitrack_tap_create = reinterpret_cast<AvcfResolvedSymbols::MTMultitrackAudioProcessingTapCreateFn>(
            GetProcAddress(cm_mod, MAKEINTRESOURCEA(3330)));
        s.mt_audio_tap_get_track_source_audio =
            reinterpret_cast<AvcfResolvedSymbols::MTAudioProcessingTapGetTrackSourceAudioFn>(
                GetProcAddress(cm_mod, MAKEINTRESOURCEA(3331)));
    }

    // CoreFoundation.dll
    s.cf_release = resolve_proc<AvcfResolvedSymbols::CFReleaseFn>(cf_mod, "CFRelease");
    s.cf_retain = resolve_proc<AvcfResolvedSymbols::CFRetainFn>(cf_mod, "CFRetain");
    s.cf_array_get_count = resolve_proc<AvcfResolvedSymbols::CFArrayGetCountFn>(cf_mod, "CFArrayGetCount");
    s.cf_array_get_value_at_index = resolve_proc<AvcfResolvedSymbols::CFArrayGetValueAtIndexFn>(
        cf_mod, "CFArrayGetValueAtIndex");
    s.cf_array_create = resolve_proc<AvcfResolvedSymbols::CFArrayCreateFn>(cf_mod, "CFArrayCreate");
    s.cf_array_callbacks = resolve_data<const void*>(cf_mod, "kCFTypeArrayCallBacks");
    s.cf_dict_contains_key = resolve_proc<AvcfResolvedSymbols::CFDictionaryContainsKeyFn>(
        cf_mod, "CFDictionaryContainsKey");
    s.cf_dict_get_value = resolve_proc<AvcfResolvedSymbols::CFDictionaryGetValueFn>(
        cf_mod, "CFDictionaryGetValue");
    s.cf_dict_get_count = resolve_proc<AvcfResolvedSymbols::CFDictionaryGetCountFn>(
        cf_mod, "CFDictionaryGetCount");
    s.cf_dict_get_keys_and_values = resolve_proc<AvcfResolvedSymbols::CFDictionaryGetKeysAndValuesFn>(
        cf_mod, "CFDictionaryGetKeysAndValues");
    s.cf_dict_create_mutable = resolve_proc<AvcfResolvedSymbols::CFDictionaryCreateMutableFn>(
        cf_mod, "CFDictionaryCreateMutable");
    s.cf_dict_create_mutable_copy = resolve_proc<AvcfResolvedSymbols::CFDictionaryCreateMutableCopyFn>(
        cf_mod, "CFDictionaryCreateMutableCopy");
    s.cf_dict_set_value = resolve_proc<AvcfResolvedSymbols::CFDictionarySetValueFn>(
        cf_mod, "CFDictionarySetValue");
    s.cf_boolean_get_value = resolve_proc<AvcfResolvedSymbols::CFBooleanGetValueFn>(
        cf_mod, "CFBooleanGetValue");
    s.cf_string_get_cstring = resolve_proc<AvcfResolvedSymbols::CFStringGetCStringFn>(
        cf_mod, "CFStringGetCString");
    s.cf_string_get_type_id = resolve_proc<AvcfResolvedSymbols::CFStringGetTypeIDFn>(
        cf_mod, "CFStringGetTypeID");
    s.cf_number_get_type_id = resolve_proc<AvcfResolvedSymbols::CFNumberGetTypeIDFn>(
        cf_mod, "CFNumberGetTypeID");
    s.cf_number_get_value = resolve_proc<AvcfResolvedSymbols::CFNumberGetValueFn>(
        cf_mod, "CFNumberGetValue");
    s.cf_url_get_string = resolve_proc<AvcfResolvedSymbols::CFURLGetStringFn>(
        cf_mod, "CFURLGetString");
    s.cf_boolean_true_ptr = resolve_data<const void* const*>(cf_mod, "kCFBooleanTrue");
    s.cf_dict_key_callbacks = resolve_data<const void*>(cf_mod, "kCFTypeDictionaryKeyCallBacks");
    s.cf_dict_value_callbacks = resolve_data<const void*>(cf_mod, "kCFTypeDictionaryValueCallBacks");

    g_avcf.syms = s;
    g_avcf.cf_get_type_id = resolve_proc<CFGetTypeIDFn>(cf_mod, "CFGetTypeID");
    g_avcf.cf_boolean_get_type_id = resolve_proc<CFBooleanGetTypeIDFn>(cf_mod, "CFBooleanGetTypeID");
    g_avcf.cf_equal = resolve_proc<CFEqualFn>(cf_mod, "CFEqual");
}

bool patch_iat_entry(void** slot, void* replacement, std::atomic<void*>& orig_store, const char* name) {
    if (!slot || !replacement) return false;
    void* current = *slot;
    // Never overwrite orig_store with nullptr or our own hook (prevents self-recursion on double-patch).
    if (!current || current == replacement) {
        return false;
    }
    // Pre-populate original target before swapping so any concurrent caller immediately
    // hitting our hook never observes a null original pointer.
    orig_store.store(current, std::memory_order_release);

    DWORD old_prot = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old_prot)) {
        return false;
    }
    void* prev = InterlockedExchangePointer(slot, replacement);
    if (prev && prev != replacement) {
        orig_store.store(prev, std::memory_order_release);
    }
    DWORD ignored = 0;
    VirtualProtect(slot, sizeof(void*), old_prot, &ignored);

    g_avcf.patched_slots.push_back(PatchedIatSlot{slot, prev, name});
    return true;
}

void restore_all_iat_entries() {
    for (const auto& entry : g_avcf.patched_slots) {
        if (!entry.slot || !entry.original) continue;
        DWORD old_prot = 0;
        if (VirtualProtect(entry.slot, sizeof(void*), PAGE_READWRITE, &old_prot)) {
            InterlockedExchangePointer(entry.slot, entry.original);
            DWORD ignored = 0;
            VirtualProtect(entry.slot, sizeof(void*), old_prot, &ignored);
        }
    }
    g_avcf.patched_slots.clear();
    g_avcf.patched_iat_count.store(0u, std::memory_order_release);
}

std::uint32_t patch_main_exe_avcf_iat() {
    HMODULE exe_mod = GetModuleHandleW(nullptr);
    if (!exe_mod) return 0u;

    const auto* base = reinterpret_cast<const std::uint8_t*>(exe_mod);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0u;

    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        return 0u;
    }

    const IMAGE_DATA_DIRECTORY& imp_dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (imp_dir.VirtualAddress == 0u || imp_dir.Size == 0u) {
        return 0u;
    }

    struct HookSpec {
        const char* name;
        void* replacement;
        std::atomic<void*>* orig_store;
    };
    const HookSpec specs[] = {
        {"AVCFQueuePlayerCreateWithPlayerItemsAndOptions",
         reinterpret_cast<void*>(&hooked_queue_player_create),
         &g_avcf.orig_queue_player_create},
        {"AVCFQueuePlayerInsertItem",
         reinterpret_cast<void*>(&hooked_queue_player_insert_item),
         &g_avcf.orig_queue_player_insert_item},
        {"AVCFQueuePlayerRemoveItem",
         reinterpret_cast<void*>(&hooked_queue_player_remove_item),
         &g_avcf.orig_queue_player_remove_item},
        {"AVCFQueuePlayerRemoveAllItems",
         reinterpret_cast<void*>(&hooked_queue_player_remove_all_items),
         &g_avcf.orig_queue_player_remove_all_items},
        {"AVCFQueuePlayerAdvanceToNextItem",
         reinterpret_cast<void*>(&hooked_queue_player_advance_to_next),
         &g_avcf.orig_queue_player_advance_to_next},
        {"AVCFPlayerItemSetAudioTapProcessor",
         reinterpret_cast<void*>(&hooked_item_set_audio_tap),
         &g_avcf.orig_item_set_audio_tap},
        {"AVCFPlayerItemSetForwardPlaybackEndTime",
         reinterpret_cast<void*>(&hooked_item_set_forward_end_time),
         &g_avcf.orig_item_set_forward_end_time},
        {"AVCFPlayerSetRate",
         reinterpret_cast<void*>(&hooked_player_set_rate),
         &g_avcf.orig_player_set_rate},
        {"AVCFPlayerSetVolume",
         reinterpret_cast<void*>(&hooked_player_set_volume),
         &g_avcf.orig_player_set_volume},
    };

    std::uint32_t patched = 0u;
    const auto* desc = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + imp_dir.VirtualAddress);
    for (; desc->Name != 0u; ++desc) {
        const char* dll_name = reinterpret_cast<const char*>(base + desc->Name);
        if (_stricmp(dll_name, "AVFoundationCF.dll") != 0) {
            continue;
        }
        if (desc->OriginalFirstThunk == 0u || desc->FirstThunk == 0u) {
            continue;
        }

        const auto* ilt = reinterpret_cast<const IMAGE_THUNK_DATA64*>(base + desc->OriginalFirstThunk);
        auto* iat = reinterpret_cast<IMAGE_THUNK_DATA64*>(
            const_cast<std::uint8_t*>(base + desc->FirstThunk));

        for (; ilt->u1.AddressOfData != 0u; ++ilt, ++iat) {
            if (IMAGE_SNAP_BY_ORDINAL64(ilt->u1.Ordinal)) {
                continue;
            }
            const auto* by_name = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + ilt->u1.AddressOfData);
            const char* fn_name = reinterpret_cast<const char*>(by_name->Name);

            for (const auto& spec : specs) {
                if (std::strcmp(fn_name, spec.name) == 0) {
                    auto** slot = reinterpret_cast<void**>(&iat->u1.Function);
                    if (patch_iat_entry(slot, spec.replacement, *spec.orig_store, spec.name)) {
                        ++patched;
                    }
                    break;
                }
            }
        }
    }

    g_avcf.patched_iat_count.store(patched, std::memory_order_release);
    return patched;
}

void log_symbol_resolution_summary(HMODULE avcf_mod, HMODULE cm_mod, HMODULE cf_mod, std::uint32_t patched_count) {
    const auto& s = g_avcf.syms;
    auto yn = [](auto p) -> const char* { return (p != nullptr) ? "OK" : "MISSING"; };

    std::ostringstream oss;
    oss << "=== AvcfOverlapController install (PID=" << GetCurrentProcessId()
        << " AVFoundationCF=" << format_ptr(avcf_mod)
        << " CoreMedia=" << format_ptr(cm_mod)
        << " CoreFoundation=" << format_ptr(cf_mod)
        << " patched_iat=" << patched_count << "/9) ===";
    g_avcf.logger.enqueue(oss.str());

    std::ostringstream caps;
    caps << "CAPABILITIES read_times=" << (s.can_read_item_times() ? "1" : "0")
         << " control_overlap=" << (s.can_control_overlap() ? "1" : "0")
         << " trigger_mix_now=" << (s.can_trigger_mix_now() ? "1" : "0")
         << " audio_mix=" << (s.can_audio_mix() ? "1" : "0")
         << " audio_tap=" << (s.can_audio_tap() ? "1" : "0");
    g_avcf.logger.enqueue(caps.str());

    std::ostringstream syms_log;
    syms_log << "EXPORTS"
             << " QueueTypeID=" << yn(s.queue_player_get_type_id)
             << " QueueCreate=" << yn(s.queue_player_create)
             << " InsertItem=" << yn(s.queue_player_insert_item)
             << " AdvanceNext=" << yn(s.queue_player_advance_to_next)
             << " CopyItems=" << yn(s.queue_player_copy_current_items)
             << " CopyCurItem=" << yn(s.player_copy_current_item)
             << " SetRate=" << yn(s.player_set_rate)
             << " CanOverlap=" << yn(s.player_can_overlap_between_items)
             << " GetSupportsAdv=" << yn(s.player_get_supports_advance_time)
             << " SetAudioTap=" << yn(s.item_set_audio_tap_processor)
             << " SetFwdEnd=" << yn(s.item_set_forward_playback_end_time)
             << " SetAdvOverlap=" << yn(s.item_set_advance_time_for_overlap)
             << " GetAdvOverlap=" << yn(s.item_get_advance_time_for_overlap)
             << " GetDur=" << yn(s.item_get_duration)
             << " GetCur=" << yn(s.item_get_current_time)
             << " SeekTol=" << yn(s.item_seek_to_time_with_tolerance)
             << " SetAudioMix=" << yn(s.item_set_audio_mix)
             << " MixMutable=" << yn(s.audio_mix_create_mutable)
             << " MixSetParams=" << yn(s.audio_mix_set_input_parameters)
             << " MixWithTrack=" << yn(s.audio_mix_input_create_with_track)
             << " MixCrossfade=" << yn(s.audio_mix_input_create_crossfade)
             << " MixTimePitch=" << yn(s.audio_mix_input_set_time_pitch_algo)
             << " MixVolRamp=" << yn(s.audio_mix_input_set_volume_ramp_with_mode)
             << " CopyTracks=" << yn(s.item_copy_tracks)
             << " TrackCopyAsset=" << yn(s.item_track_copy_asset_track)
             << " Spectral=" << yn(s.time_pitch_algo_spectral_ptr)
             << " CMTimeMakeSec=" << yn(s.cmtime_make_with_seconds)
             << " CMTimeGetSec=" << yn(s.cmtime_get_seconds)
             << " MTTapCreate=" << yn(s.mt_audio_tap_create)
             << " MTTapGetSrc=" << yn(s.mt_audio_tap_get_source_audio)
             << " MTMultiCreate=" << yn(s.mt_multitrack_tap_create)
             << " MTTrackSrc=" << yn(s.mt_audio_tap_get_track_source_audio)
             << " MetaFmts=" << yn(s.asset_copy_available_metadata_formats)
             << " MetaForFmt=" << yn(s.asset_copy_metadata_for_format)
             << " AssetURL=" << yn(s.url_asset_copy_url)
             << " IsSpatial=" << yn(s.item_is_rendering_spatial_audio)
             << " SetMCh=" << yn(s.player_set_multichannel_strategy)
             << " PreferStereoKey=" << yn(s.multichannel_strategy_prefer_stereo_ptr);
    g_avcf.logger.enqueue(syms_log.str());

    // Self-check CMTime Win64 ABI round-trip (non-invasive pure CoreMedia call).
    if (s.cmtime_make_with_seconds && s.cmtime_get_seconds) {
        const CMTime probe = s.cmtime_make_with_seconds(16.5, 600);
        const double rt = s.cmtime_get_seconds(probe);
        std::ostringstream abi;
        abi << "CMTIME_ABI_CHECK make(16.5, 600) -> " << format_cmtime(probe)
            << " get_seconds=" << std::fixed << std::setprecision(3) << rt;
        g_avcf.logger.enqueue(abi.str());
    }
}

} // namespace

AvcfOverlapController::AvcfOverlapController(std::filesystem::path data_root, LogCallback on_log)
    : data_root_(std::move(data_root)), on_log_(std::move(on_log)) {}

AvcfOverlapController::~AvcfOverlapController() {
    uninstall();
}

bool AvcfOverlapController::install() {
    std::scoped_lock lk(g_avcf.lifecycle_mu);
    if (installed_) return true;
    if (g_avcf.hook_active.load(std::memory_order_acquire)) {
        if (on_log_) {
            on_log_("[AvcfOverlapController] Global AVFoundationCF IAT hook already active in another instance.");
        }
        return false;
    }

    HMODULE avcf_mod = GetModuleHandleW(L"AVFoundationCF.dll");
    HMODULE cm_mod = GetModuleHandleW(L"CoreMedia.dll");
    HMODULE cf_mod = GetModuleHandleW(L"CoreFoundation.dll");
    if (!avcf_mod) {
        if (on_log_) {
            on_log_("[AvcfOverlapController] AVFoundationCF.dll not loaded in host process; failing open cleanly.");
        }
        return false;
    }

    const std::filesystem::path root = data_root_.empty() ? resolve_default_data_root() : data_root_;
    g_avcf.logger.start(root / "logs" / "avcf-probe.log");

    resolve_all_symbols(avcf_mod, cm_mod, cf_mod);
    g_avcf.hook_active.store(true, std::memory_order_release);

    const std::uint32_t patched = patch_main_exe_avcf_iat();
    log_symbol_resolution_summary(avcf_mod, cm_mod, cf_mod, patched);

    if (patched == 0u) {
        g_avcf.hook_active.store(false, std::memory_order_release);
        g_avcf.logger.enqueue("No AVFoundationCF.dll IAT slots matched in host executable; failing open cleanly.");
        g_avcf.logger.stop();
        if (on_log_) {
            on_log_("[AvcfOverlapController] No AVFoundationCF.dll IAT entries matched; failing open.");
        }
        return false;
    }

    installed_ = true;
    if (on_log_) {
        on_log_("[AvcfOverlapController] Installed x64 IAT probe (" + std::to_string(patched) +
                "/9 hooks) -> " + (root / "logs" / "avcf-probe.log").string());
    }
    return true;
}

void AvcfOverlapController::uninstall() {
    std::scoped_lock lk(g_avcf.lifecycle_mu);
    if (!installed_) return;

    g_avcf.hook_active.store(false, std::memory_order_release);
    restore_all_iat_entries();
    release_all_overlap_items("uninstall");
    {
        void* def_tap = nullptr;
        {
            std::scoped_lock ov_lk(g_avcf.overlap_state_mu);
            def_tap = g_avcf.apple_default_tap;
            g_avcf.apple_default_tap = nullptr;
        }
        if (def_tap && g_avcf.syms.cf_release) {
            g_avcf.syms.cf_release(def_tap);
        }
    }
    set_retained_queue_player(nullptr);
    g_avcf.logger.enqueue("=== AvcfOverlapController uninstall ===");
    g_avcf.logger.stop();
    installed_ = false;
}

bool AvcfOverlapController::is_installed() const noexcept {
    return installed_ && g_avcf.hook_active.load(std::memory_order_acquire);
}

bool AvcfOverlapController::has_active_queue_player() const noexcept {
    return g_avcf.has_queue_player.load(std::memory_order_acquire);
}

bool AvcfOverlapController::set_next_overlap_seconds(
    double overlap_sec,
    double track_b_cue_in_sec,
    bool force_reapply) {
    if (!is_installed()) return false;
    CfGuard player_guard(copy_active_queue_player_retained());
    void* player = player_guard.ptr;
    if (!player || !g_avcf.syms.can_control_overlap() || !std::isfinite(overlap_sec)) {
        return false;
    }

    // Never overwrite itemB's active fade-in AVCFAudioMix while a native overlap is in progress;
    // returning false lets sync_avcf_controls retry automatically as soon as the overlap finishes.
    if (overlap_sec > 0.05 && g_avcf.active_overlap_start_tick_ms.load(std::memory_order_acquire) != 0u) {
        return false;
    }

    // If AutoMix is explicitly cleared while an overlap is active, finalize retained itemA cleanly.
    if (overlap_sec <= 0.05 && g_avcf.active_overlap_start_tick_ms.load(std::memory_order_acquire) != 0u) {
        finalize_active_overlap("automix_cleared");
    }

    void* item = copy_current_item_retained(player);
    if (!item) {
        g_avcf.logger.enqueue("CTRL set_next_overlap_seconds skipped: no current item on player=" + format_ptr(player));
        return false;
    }

    CMTime before_adv{};
    std::string before_str = "n/a";
    if (g_avcf.syms.item_get_advance_time_for_overlap) {
        before_adv = g_avcf.syms.item_get_advance_time_for_overlap(item);
        before_str = format_cmtime(before_adv);
    }

    // Just-In-Time (JIT) overlap arming lead window:
    // Empirically proven on Windows CoreMedia!FigPlayerOverlap + WMF:
    //  1. Calling AVCFPlayerItemSetAdvanceTimeForOverlappedPlayback early puts FigPlayerOverlap into
    //     pre-armed overlap-waiting mode (injecting 400 Hz / mod480 sinc-impulse crackles on 44.1 kHz
    //     streams until adv_ts is crossed, AND causing mid-song Shuffle WASAPI teardowns).
    //  2. Arming ONLY ~0.18s before adv_ts when itemB is already TAP_PREPARE'd (or 1.40s if itemB
    //     still needs network/decrypt prepare) keeps 99.9% of every song 100% stock single-player,
    //     while our pre-arm C2 Quintic Hermite de-glitcher keeps the brief arm window 100% clean!
    constexpr double kJitPreparedLeadSec = 0.18;
    constexpr double kJitUnpreparedLeadSec = 1.40;

    // FigPlayerOverlap semantics (verified via CoreMedia.dll FigPlayerOverlap):
    //   advanceTimeForOverlappedPlayback is an ABSOLUTE playback timestamp in itemA's timeline
    //   satisfying: currentTime < advanceTime < effectiveEndTime <= duration.
    //   Passing kCMTimeInvalid disables overlapped playback cleanly.
    if (overlap_sec <= 0.05) {
        g_avcf.pending_jit_active.store(false, std::memory_order_release);
        g_avcf.pending_jit_overlap_sec.store(0.0, std::memory_order_relaxed);
        g_avcf.pending_jit_cue_in_sec.store(0.0, std::memory_order_relaxed);
        g_avcf.last_logged_jit_item.store(nullptr, std::memory_order_relaxed);
        g_avcf.last_logged_jit_overlap_sec.store(0.0, std::memory_order_relaxed);

        bool was_attached_to_item = false;
        {
            std::scoped_lock lk(g_avcf.overlap_state_mu);
            was_attached_to_item =
                (g_avcf.scheduled_locked_item_a == item) ||
                (g_avcf.retained_scheduled_item_a == item);
            if (g_avcf.scheduled_locked_item_a == item) {
                g_avcf.scheduled_locked_item_a = nullptr;
            }
        }
        if (TapFadeContext* ctx_a = lookup_tap_context_for_item(item)) {
            ctx_a->disarm();
        }
        disarm_next_item_tap(player, item);
        g_avcf.isolated_taps_handling_overlap.store(false, std::memory_order_release);
        clear_prearm_deglitch_window();
        if (!was_attached_to_item && !cmtime_is_valid(before_adv)) {
            set_retained_scheduled_item_a(nullptr);
            g_avcf.scheduled_adv_ts_sec.store(0.0, std::memory_order_relaxed);
            g_avcf.scheduled_blend_sec.store(0.0, std::memory_order_relaxed);
            g_avcf.last_advance_time_sec.store(0.0, std::memory_order_relaxed);
            g_avcf.syms.cf_release(item);
            return true;
        }

        const CMTime kInvalid{};
        g_avcf.syms.item_set_advance_time_for_overlap(item, kInvalid);
        set_retained_scheduled_item_a(nullptr);
        g_avcf.scheduled_adv_ts_sec.store(0.0, std::memory_order_relaxed);
        g_avcf.scheduled_blend_sec.store(0.0, std::memory_order_relaxed);
        g_avcf.last_advance_time_sec.store(0.0, std::memory_order_relaxed);
        std::string after_str = "n/a";
        if (g_avcf.syms.item_get_advance_time_for_overlap) {
            after_str = format_cmtime(g_avcf.syms.item_get_advance_time_for_overlap(item));
        }
        g_avcf.syms.cf_release(item);

        std::ostringstream oss;
        oss << "CTRL set_next_overlap_seconds CLEAR(kCMTimeInvalid) player=" << format_ptr(player)
            << " item=" << format_ptr(item)
            << " before=" << before_str
            << " readback=" << after_str;
        g_avcf.logger.enqueue(oss.str());
        return true;
    }

    const CMTime dur_cm = g_avcf.syms.item_get_duration(item);
    const double dur_sec = cmtime_to_seconds(dur_cm);
    if (!cmtime_is_numeric(dur_cm) || !std::isfinite(dur_sec) || dur_sec <= 2.5) {
        // Still record JIT intent so poll_native_overlap_progress arms automatically once duration loads.
        g_avcf.pending_jit_overlap_sec.store(std::clamp(overlap_sec, 1.0, 24.0), std::memory_order_relaxed);
        g_avcf.pending_jit_cue_in_sec.store(std::clamp(track_b_cue_in_sec, 0.0, 15.0), std::memory_order_relaxed);
        g_avcf.pending_jit_active.store(true, std::memory_order_release);
        g_avcf.last_advance_time_sec.store(std::clamp(overlap_sec, 1.0, 24.0), std::memory_order_relaxed);
        g_avcf.syms.cf_release(item);
        g_avcf.logger.enqueue("CTRL set_next_overlap_seconds deferred: itemA duration not ready (" +
                              format_cmtime(dur_cm) + ")");
        return false;
    }

    double cur_sec = 0.0;
    bool cur_valid = false;
    if (g_avcf.syms.item_get_current_time) {
        const CMTime cur_cm = g_avcf.syms.item_get_current_time(item);
        if (cmtime_is_numeric(cur_cm)) {
            const double c = cmtime_to_seconds(cur_cm);
            if (std::isfinite(c) && c >= 0.0) {
                cur_sec = c;
                cur_valid = true;
            }
        }
    }

    const double max_overlap = std::min(24.0, dur_sec * 0.45);
    double eff_overlap = std::clamp(overlap_sec, 1.0, std::max(1.0, max_overlap));
    double adv_timestamp_sec = dur_sec - eff_overlap;

    // Always store the lightweight in-memory JIT plan (0 AVFoundationCF calls, 0 WASAPI impact!).
    const double clamped_cue = std::clamp(track_b_cue_in_sec, 0.0, 15.0);
    g_avcf.pending_jit_overlap_sec.store(eff_overlap, std::memory_order_relaxed);
    g_avcf.pending_jit_cue_in_sec.store(clamped_cue, std::memory_order_relaxed);
    g_avcf.pending_jit_active.store(true, std::memory_order_release);
    g_avcf.last_advance_time_sec.store(eff_overlap, std::memory_order_relaxed);

    const bool next_ready = is_next_item_prepared(player, item);
    const double jit_arm_lead = next_ready ? kJitPreparedLeadSec : kJitUnpreparedLeadSec;

    // Defer calling AVCFPlayerItemSetAdvanceTimeForOverlappedPlayback until cur_sec is within
    // jit_arm_lead (0.18s prepared / 1.40s unprepared) of adv_ts!
    if (!cur_valid || cur_sec < (adv_timestamp_sec - jit_arm_lead)) {
        if (cmtime_is_valid(before_adv)) {
            const CMTime kInvalid{};
            g_avcf.syms.item_set_advance_time_for_overlap(item, kInvalid);
            if (TapFadeContext* ctx_a = lookup_tap_context_for_item(item)) {
                ctx_a->disarm();
            }
            disarm_next_item_tap(player, item);
            g_avcf.isolated_taps_handling_overlap.store(false, std::memory_order_release);
            clear_prearm_deglitch_window();
            set_retained_scheduled_item_a(nullptr);
            g_avcf.scheduled_adv_ts_sec.store(0.0, std::memory_order_relaxed);
            g_avcf.scheduled_blend_sec.store(0.0, std::memory_order_relaxed);
        }

        const void* prev_log_item = g_avcf.last_logged_jit_item.load(std::memory_order_relaxed);
        const double prev_log_ov = g_avcf.last_logged_jit_overlap_sec.load(std::memory_order_relaxed);
        if (prev_log_item != item || std::abs(prev_log_ov - eff_overlap) >= 0.25) {
            g_avcf.last_logged_jit_item.store(item, std::memory_order_relaxed);
            g_avcf.last_logged_jit_overlap_sec.store(eff_overlap, std::memory_order_relaxed);
            std::ostringstream oss;
            oss << "CTRL jit_plan_stored player=" << format_ptr(player)
                << " item=" << format_ptr(item)
                << " cur=" << std::fixed << std::setprecision(3) << cur_sec << "s"
                << " dur=" << dur_sec << "s"
                << " target_adv_ts=" << adv_timestamp_sec << "s"
                << " eff_overlap=" << eff_overlap << "s"
                << " cue=" << clamped_cue << "s"
                << " prepB=" << (next_ready ? "1" : "0")
                << " arm_at=" << std::max(0.0, adv_timestamp_sec - jit_arm_lead) << "s";
            g_avcf.logger.enqueue(oss.str());
        }

        g_avcf.syms.cf_release(item);
        return true;
    }

    // Already inside the JIT arming window (e.g. user seeked near outro or short track): arm now!
    if (!force_reapply) {
        std::scoped_lock lk(g_avcf.overlap_state_mu);
        if (g_avcf.scheduled_locked_item_a == item && g_avcf.retained_scheduled_item_a == item) {
            g_avcf.syms.cf_release(item);
            return true;
        }
    }

    if (cur_sec >= dur_sec - 1.5) {
        g_avcf.syms.cf_release(item);
        g_avcf.logger.enqueue("CTRL set_next_overlap_seconds skipped: itemA already near end (cur=" +
                              std::to_string(cur_sec) + "s dur=" + std::to_string(dur_sec) + "s)");
        return false;
    }
    const double min_adv_gap = next_ready ? 0.08 : 0.35;
    const double bump_adv_gap = next_ready ? 0.14 : 0.50;
    if (adv_timestamp_sec <= cur_sec + min_adv_gap) {
        adv_timestamp_sec = std::min(cur_sec + bump_adv_gap, dur_sec - 1.0);
        eff_overlap = std::max(0.5, dur_sec - adv_timestamp_sec);
    }

    const int can_ov = query_can_overlap_pair(player);
    const int supp_ov = query_supports_overlap(player);

    if (clamped_cue > 0.35) {
        static_cast<void>(cue_next_item_seconds(clamped_cue));
    }

    const double delay_s = std::clamp(adv_timestamp_sec - cur_sec, 0.0, 2.0);
    mark_prearm_deglitch_window(delay_s);
    const CMTime target = make_cmtime_seconds(adv_timestamp_sec, 600);
    g_avcf.syms.item_set_advance_time_for_overlap(item, target);

    std::string after_str = "n/a";
    double readback_overlap = eff_overlap;
    if (g_avcf.syms.item_get_advance_time_for_overlap) {
        const CMTime after = g_avcf.syms.item_get_advance_time_for_overlap(item);
        after_str = format_cmtime(after);
        if (cmtime_is_numeric(after)) {
            const double rb_ts = cmtime_to_seconds(after);
            if (std::isfinite(rb_ts) && rb_ts > 0.0 && rb_ts < dur_sec) {
                readback_overlap = dur_sec - rb_ts;
            }
        }
    }
    g_avcf.last_advance_time_sec.store(readback_overlap, std::memory_order_relaxed);
    g_avcf.scheduled_adv_ts_sec.store(adv_timestamp_sec, std::memory_order_relaxed);
    g_avcf.scheduled_blend_sec.store(readback_overlap, std::memory_order_relaxed);
    g_avcf.scheduled_cue_in_sec.store(clamped_cue, std::memory_order_relaxed);
    set_retained_scheduled_item_a(item);
    {
        std::scoped_lock lk(g_avcf.overlap_state_mu);
        g_avcf.scheduled_locked_item_a = item;
    }
    attach_isolated_overlap_taps(player, item, delay_s, readback_overlap, "jit_direct_arm");

    g_avcf.syms.cf_release(item);

    std::ostringstream oss;
    oss << "CTRL set_next_overlap_seconds (JIT_ARMED) player=" << format_ptr(player)
        << " item=" << format_ptr(item)
        << " req_overlap=" << std::fixed << std::setprecision(3) << overlap_sec << "s"
        << " cur=" << cur_sec << "s dur=" << dur_sec << "s"
        << " adv_ts=" << adv_timestamp_sec << "s"
        << " eff_overlap=" << readback_overlap << "s"
        << " supports_ov=" << supp_ov
        << " can_overlap=" << can_ov
        << " force=" << (force_reapply ? "1" : "0")
        << " before=" << before_str
        << " readback_ts=" << after_str;
    g_avcf.logger.enqueue(oss.str());
    return true;
}

bool AvcfOverlapController::trigger_mix_now(
    double blend_sec,
    double track_b_cue_in_sec,
    double requested_lead_in_sec) {
    if (!is_installed()) return false;
    CfGuard player_guard(copy_active_queue_player_retained());
    void* player = player_guard.ptr;
    if (!player || !g_avcf.syms.can_trigger_mix_now() || !std::isfinite(blend_sec)) {
        return false;
    }

    if (query_queue_depth(player) < 2u) {
        g_avcf.logger.enqueue("CTRL trigger_mix_now skipped: queue_depth < 2 (no Up Next item).");
        return false;
    }

    // If a previous overlap is still active when the user triggers a new Mix Now, finalize it cleanly.
    if (g_avcf.active_overlap_start_tick_ms.load(std::memory_order_acquire) != 0u) {
        finalize_active_overlap("superseded_by_mix_now");
    }

    void* item = copy_current_item_retained(player);
    if (!item) {
        g_avcf.logger.enqueue("CTRL trigger_mix_now skipped: no current item on player=" + format_ptr(player));
        return false;
    }

    const CMTime cur_cm = g_avcf.syms.item_get_current_time(item);
    const double cur_sec = cmtime_to_seconds(cur_cm);
    if (!cmtime_is_numeric(cur_cm) || !std::isfinite(cur_sec) || cur_sec < 0.0) {
        g_avcf.syms.cf_release(item);
        g_avcf.logger.enqueue("CTRL trigger_mix_now skipped: non-numeric current time " + format_cmtime(cur_cm));
        return false;
    }

    // Root Cause #1A + #2 fix:
    //  - When itemB already completed TAP_PREPARE, use ultra-short 0.18s lead-in (or beat-quantized
    //    lead-in [0.25..0.95]s if requested) so FigPlayerOverlap spends minimal time pre-armed.
    //  - When itemB is NOT prepared yet (still fetching/decrypting right after queue insert),
    //    give 1.40s lead-in so TAP_PREPARE finishes BEFORE adv_ts, preventing hard mid-waveform POPs
    //    and 240 ms silent dropouts!
    constexpr double kPreparedLeadInSec = 0.18;
    constexpr double kUnpreparedLeadInSec = 1.40;
    const bool next_ready = is_next_item_prepared(player, item);
    double lead_in_sec = kPreparedLeadInSec;
    if (!next_ready) {
        lead_in_sec = kUnpreparedLeadInSec;
    } else if (std::isfinite(requested_lead_in_sec) && requested_lead_in_sec >= 0.15 && requested_lead_in_sec <= 1.20) {
        lead_in_sec = requested_lead_in_sec;
    }

    double adv_timestamp_sec = cur_sec + lead_in_sec;
    double eff_blend = std::clamp(blend_sec, 2.0, 24.0);
    double target_end = adv_timestamp_sec + eff_blend;

    double dur_sec = std::numeric_limits<double>::quiet_NaN();
    if (g_avcf.syms.item_get_duration) {
        const CMTime dur_cm = g_avcf.syms.item_get_duration(item);
        if (cmtime_is_numeric(dur_cm)) {
            dur_sec = cmtime_to_seconds(dur_cm);
            if (std::isfinite(dur_sec) && dur_sec > 0.0) {
                if (cur_sec >= dur_sec - 1.2) {
                    g_avcf.syms.cf_release(item);
                    g_avcf.logger.enqueue("CTRL trigger_mix_now skipped: already at end of item.");
                    return false;
                }
                if (target_end > dur_sec) {
                    target_end = dur_sec;
                    eff_blend = std::max(0.5, target_end - adv_timestamp_sec);
                }
                if (adv_timestamp_sec >= target_end - 0.5) {
                    adv_timestamp_sec = std::max(cur_sec + 0.18, target_end - 0.5);
                    eff_blend = std::max(0.25, target_end - adv_timestamp_sec);
                }
            }
        }
    }

    const double actual_lead = std::max(0.0, adv_timestamp_sec - cur_sec);
    const int can_ov = query_can_overlap_pair(player);
    const int supp_ov = query_supports_overlap(player);

    const CMTime end_cm = make_cmtime_seconds(target_end, 600);
    const CMTime adv_cm = make_cmtime_seconds(adv_timestamp_sec, 600);

    // Seek Track B cue-in ONLY right here at Mix Now (never mid-song!).
    if (track_b_cue_in_sec > 0.35) {
        static_cast<void>(cue_next_item_seconds(track_b_cue_in_sec));
    }

    // Arm pre-arm de-glitch window BEFORE setting advanceTime so WASAPI de-glitcher covers t_arm..t_adv+1.25s!
    mark_prearm_deglitch_window(actual_lead);
    g_avcf.syms.item_set_forward_playback_end_time(item, end_cm);
    g_avcf.syms.item_set_advance_time_for_overlap(item, adv_cm);

    std::string readback_adv = "n/a";
    if (g_avcf.syms.item_get_advance_time_for_overlap) {
        readback_adv = format_cmtime(g_avcf.syms.item_get_advance_time_for_overlap(item));
    }
    g_avcf.last_advance_time_sec.store(eff_blend, std::memory_order_relaxed);
    g_avcf.scheduled_adv_ts_sec.store(adv_timestamp_sec, std::memory_order_relaxed);
    g_avcf.scheduled_blend_sec.store(eff_blend, std::memory_order_relaxed);
    g_avcf.scheduled_cue_in_sec.store(std::clamp(track_b_cue_in_sec, 0.0, 15.0), std::memory_order_relaxed);
    set_retained_scheduled_item_a(item);
    {
        std::scoped_lock lk(g_avcf.overlap_state_mu);
        g_avcf.scheduled_locked_item_a = item;
    }
    attach_isolated_overlap_taps(player, item, actual_lead, eff_blend, "trigger_mix_now");

    g_avcf.syms.cf_release(item);

    std::ostringstream oss;
    oss << "CTRL trigger_mix_now player=" << format_ptr(player)
        << " item=" << format_ptr(item)
        << " cur=" << std::fixed << std::setprecision(3) << cur_sec << "s"
        << " dur=";
    if (std::isfinite(dur_sec)) {
        oss << dur_sec << "s";
    } else {
        oss << "n/a";
    }
    oss << " lead=" << actual_lead << "s"
        << " prepB=" << (next_ready ? "1" : "0")
        << " adv_ts=" << adv_timestamp_sec << "s"
        << " target_end=" << target_end << "s"
        << " blend=" << eff_blend << "s"
        << " supports_ov=" << supp_ov
        << " can_overlap=" << can_ov
        << " readback_adv_ts=" << readback_adv;
    g_avcf.logger.enqueue(oss.str());
    return true;
}

void AvcfOverlapController::set_transition_params(const AvcfTapTransitionParams& params) noexcept {
    std::scoped_lock lk(g_avcf.overlap_state_mu);
    g_avcf.transition_params = params;
}

bool AvcfOverlapController::is_in_prearm_deglitch_window() const noexcept {
    return is_prearm_deglitch_window_active_global();
}

bool AvcfOverlapController::is_prearm_deglitch_window_active_global() noexcept {
    const std::uint64_t until_ms = g_avcf.prearm_window_until_tick_ms.load(std::memory_order_acquire);
    if (until_ms == 0u) return false;
    return GetTickCount64() <= until_ms;
}

bool AvcfOverlapController::are_isolated_taps_handling_overlap() const noexcept {
    return are_isolated_taps_handling_overlap_global();
}

bool AvcfOverlapController::are_isolated_taps_handling_overlap_global() noexcept {
    return g_avcf.isolated_taps_handling_overlap.load(std::memory_order_acquire);
}

bool AvcfOverlapController::poll_native_overlap_progress(float& progress_out) noexcept {
    progress_out = 0.0f;
    if (!is_installed()) return false;

    const std::uint64_t now_ms = GetTickCount64();
    const std::uint64_t start_ms = g_avcf.active_overlap_start_tick_ms.load(std::memory_order_acquire);
    const std::uint64_t dur_ms = g_avcf.active_overlap_duration_ms.load(std::memory_order_relaxed);
    if (start_ms > 0u && dur_ms > 0u) {
        if (g_avcf.active_overlap_seek_cancelled.exchange(false, std::memory_order_acq_rel)) {
            finalize_active_overlap("seek_mid_overlap");
            return false;
        }
        const std::uint64_t elapsed = (now_ms >= start_ms) ? (now_ms - start_ms) : 0u;
        if (elapsed < dur_ms) {
            // Detect user scrub/skip inside itemB while the overlap is active and immediately end
            // the overlap so itemB stays at clean full volume instead of fighting itemA's outro.
            {
                CfGuard poll_player(copy_active_queue_player_retained());
                void* cur_b = copy_current_item_retained(poll_player.ptr);
                void* act_a = nullptr;
                {
                    std::scoped_lock lk(g_avcf.overlap_state_mu);
                    act_a = g_avcf.retained_active_item_a;
                }
                if (cur_b && cur_b != act_a && g_avcf.syms.item_get_current_time) {
                    const CMTime b_cm = g_avcf.syms.item_get_current_time(cur_b);
                    if (cmtime_is_numeric(b_cm)) {
                        const double b_sec = cmtime_to_seconds(b_cm);
                        if (std::isfinite(b_sec)) {
                            const double prev_b = g_avcf.active_overlap_last_b_cur_sec.load(std::memory_order_relaxed);
                            const std::uint64_t prev_t = g_avcf.active_overlap_last_b_tick_ms.load(std::memory_order_relaxed);
                            bool seeked = false;
                            if (prev_b >= 0.0 && prev_t > 0u && now_ms >= prev_t) {
                                const double dt_wall = static_cast<double>(now_ms - prev_t) * 0.001;
                                const double drift = std::abs((b_sec - prev_b) - dt_wall);
                                if (drift > 1.25) {
                                    seeked = true;
                                }
                            }
                            g_avcf.active_overlap_last_b_cur_sec.store(b_sec, std::memory_order_relaxed);
                            g_avcf.active_overlap_last_b_tick_ms.store(now_ms, std::memory_order_relaxed);
                            if (seeked) {
                                if (TapFadeContext* ctx_b = lookup_tap_context_for_item(cur_b)) {
                                    ctx_b->disarm();
                                }
                                if (g_avcf.syms.cf_release) g_avcf.syms.cf_release(cur_b);
                                finalize_active_overlap("seek_mid_overlap");
                                return false;
                            }
                        }
                    }
                }
                if (cur_b && g_avcf.syms.cf_release) g_avcf.syms.cf_release(cur_b);
            }
            progress_out = std::clamp(static_cast<float>(elapsed) / static_cast<float>(dur_ms), 0.0f, 1.0f);

            // 1 Hz dual-deck diagnostic logging: verify BOTH itemA and itemB keep advancing!
            const std::uint64_t last_diag =
                g_avcf.active_overlap_last_diag_tick_ms.load(std::memory_order_relaxed);
            if (last_diag == 0u || (now_ms >= last_diag && (now_ms - last_diag) >= 1000u)) {
                g_avcf.active_overlap_last_diag_tick_ms.store(now_ms, std::memory_order_relaxed);

                void* local_item_a = nullptr;
                bool tap_deferred = false;
                {
                    std::scoped_lock lk(g_avcf.overlap_state_mu);
                    if (g_avcf.retained_active_item_a && g_avcf.syms.cf_retain) {
                        local_item_a = const_cast<void*>(g_avcf.syms.cf_retain(g_avcf.retained_active_item_a));
                    }
                    tap_deferred = g_avcf.deferred_tap_clear_active;
                }

                CfGuard diag_player(copy_active_queue_player_retained());
                void* local_item_b = copy_current_item_retained(diag_player.ptr);

                try {
                    std::ostringstream oss;
                    oss << "OVERLAP_PROGRESS elapsed_ms=" << elapsed << "/" << dur_ms
                        << " progress=" << std::fixed << std::setprecision(2) << progress_out
                        << " itemA=" << format_ptr(local_item_a)
                        << " itemA_cur=" << format_item_cur_sec(local_item_a)
                        << " itemB=" << format_ptr(local_item_b)
                        << " itemB_cur=" << format_item_cur_sec(local_item_b)
                        << " same_item=" << ((local_item_a != nullptr && local_item_a == local_item_b) ? "1" : "0")
                        << " tap_deferred=" << (tap_deferred ? "1" : "0");
                    g_avcf.logger.enqueue(oss.str());
                } catch (...) {}

                if (local_item_b && g_avcf.syms.cf_release) {
                    g_avcf.syms.cf_release(local_item_b);
                }
                if (local_item_a && g_avcf.syms.cf_release) {
                    g_avcf.syms.cf_release(local_item_a);
                }
            }
            return true;
        }
        finalize_active_overlap("completed");
        return false;
    }

    CfGuard player_guard(copy_active_queue_player_retained());
    void* player = player_guard.ptr;
    void* sched_item = g_avcf.scheduled_item_a.load(std::memory_order_acquire);
    double sched_blend = g_avcf.scheduled_blend_sec.load(std::memory_order_relaxed);

    // Just-In-Time (JIT) natural outro arming:
    // Keep advanceTimeForOverlappedPlayback == kCMTimeInvalid for 99% of normal playback,
    // and arm CoreMedia ONLY ~0.90s before the outro transition actually begins!
    // Throttle mid-track polling to 250 ms (4 Hz instead of 66 Hz) and skip is_next_item_prepared
    // until within 4 seconds of the outro to avoid contending on CoreMedia's FigPlayer lock.
    static std::atomic<std::uint64_t> s_last_jit_poll_ms{0u};
    if (!sched_item && g_avcf.pending_jit_active.load(std::memory_order_acquire) &&
        player && g_avcf.syms.can_control_overlap() && g_avcf.syms.item_get_current_time) {
        const std::uint64_t prev_jit = s_last_jit_poll_ms.load(std::memory_order_relaxed);
        const bool jit_due = (prev_jit == 0u || now_ms < prev_jit || (now_ms - prev_jit) >= 250u);
        const double jit_ov = g_avcf.pending_jit_overlap_sec.load(std::memory_order_relaxed);
        const double jit_cue = g_avcf.pending_jit_cue_in_sec.load(std::memory_order_relaxed);
        if (jit_due && jit_ov >= 1.0) {
            s_last_jit_poll_ms.store(now_ms, std::memory_order_relaxed);
            if (query_queue_depth(player) >= 2u) {
                void* jit_cur = copy_current_item_retained(player);
                if (jit_cur) {
                    const CMTime dur_cm = g_avcf.syms.item_get_duration(jit_cur);
                    const CMTime cur_cm = g_avcf.syms.item_get_current_time(jit_cur);
                    if (cmtime_is_numeric(dur_cm) && cmtime_is_numeric(cur_cm)) {
                        const double dur_sec = cmtime_to_seconds(dur_cm);
                        const double cur_sec = cmtime_to_seconds(cur_cm);
                        if (std::isfinite(dur_sec) && std::isfinite(cur_sec) &&
                            dur_sec > 2.5 && cur_sec >= 0.0 && cur_sec < dur_sec - 1.2) {
                            const double max_ov = std::min(24.0, dur_sec * 0.45);
                            double eff_ov = std::clamp(jit_ov, 1.0, std::max(1.0, max_ov));
                            double adv_ts_jit = dur_sec - eff_ov;
                            if (cur_sec >= adv_ts_jit - 4.0) {
                                const bool next_ready = is_next_item_prepared(player, jit_cur);
                                constexpr double kJitPreparedLeadSec = 0.18;
                                constexpr double kJitUnpreparedLeadSec = 1.40;
                                const double jit_lead = next_ready ? kJitPreparedLeadSec : kJitUnpreparedLeadSec;
                                if (cur_sec >= adv_ts_jit - jit_lead) {
                                    const double min_gap = next_ready ? 0.08 : 0.35;
                                    const double bump_gap = next_ready ? 0.14 : 0.50;
                                    if (adv_ts_jit <= cur_sec + min_gap) {
                                        adv_ts_jit = std::min(cur_sec + bump_gap, dur_sec - 1.0);
                                        eff_ov = std::max(0.5, dur_sec - adv_ts_jit);
                                    }
                                    if (jit_cue > 0.35) {
                                        static_cast<void>(cue_next_item_seconds(jit_cue));
                                    }
                                    const double delay_s = std::clamp(adv_ts_jit - cur_sec, 0.0, 2.0);
                                    mark_prearm_deglitch_window(delay_s);
                                    const CMTime target = make_cmtime_seconds(adv_ts_jit, 600);
                                    g_avcf.syms.item_set_advance_time_for_overlap(jit_cur, target);

                                    double rb_ov = eff_ov;
                                    std::string rb_str = "n/a";
                                    if (g_avcf.syms.item_get_advance_time_for_overlap) {
                                        const CMTime rb = g_avcf.syms.item_get_advance_time_for_overlap(jit_cur);
                                        rb_str = format_cmtime(rb);
                                        if (cmtime_is_numeric(rb)) {
                                            const double rb_ts = cmtime_to_seconds(rb);
                                            if (std::isfinite(rb_ts) && rb_ts > 0.0 && rb_ts < dur_sec) {
                                                rb_ov = dur_sec - rb_ts;
                                            }
                                        }
                                    }

                                    g_avcf.last_advance_time_sec.store(rb_ov, std::memory_order_relaxed);
                                    g_avcf.scheduled_adv_ts_sec.store(adv_ts_jit, std::memory_order_relaxed);
                                    g_avcf.scheduled_blend_sec.store(rb_ov, std::memory_order_relaxed);
                                    g_avcf.scheduled_cue_in_sec.store(jit_cue, std::memory_order_relaxed);
                                    set_retained_scheduled_item_a(jit_cur);
                                    {
                                        std::scoped_lock lk(g_avcf.overlap_state_mu);
                                        g_avcf.scheduled_locked_item_a = jit_cur;
                                    }
                                    attach_isolated_overlap_taps(player, jit_cur, delay_s, rb_ov, "jit_natural_arm");

                                    std::ostringstream oss;
                                    oss << "CTRL jit_arm_overlap player=" << format_ptr(player)
                                        << " item=" << format_ptr(jit_cur)
                                        << " cur=" << std::fixed << std::setprecision(3) << cur_sec << "s"
                                        << " dur=" << dur_sec << "s"
                                        << " adv_ts=" << adv_ts_jit << "s"
                                        << " eff_overlap=" << rb_ov << "s"
                                        << " delay=" << delay_s << "s"
                                        << " prepB=" << (next_ready ? "1" : "0")
                                        << " readback_ts=" << rb_str;
                                    g_avcf.logger.enqueue(oss.str());

                                    sched_item = jit_cur;
                                    sched_blend = rb_ov;
                                }
                            }
                        }
                    }
                    g_avcf.syms.cf_release(jit_cur);
                }
            }
        }
    }

    if (!sched_item || sched_blend < 0.5) {
        return false;
    }

    bool tap_clear_deferred = false;
    bool taps_already_attached = false;
    {
        std::scoped_lock lk(g_avcf.overlap_state_mu);
        tap_clear_deferred = g_avcf.deferred_tap_clear_scheduled && (g_avcf.retained_scheduled_item_a == sched_item);
        taps_already_attached = g_avcf.overlap_taps_attached_scheduled && (g_avcf.retained_scheduled_item_a == sched_item);
    }

    void* cur_item = copy_current_item_retained(player);
    if (!cur_item) {
        return false;
    }

    bool triggered = false;
    const char* reason = "";
    bool triggered_early = false;
    double cur_sec_for_prearm = -1.0;
    const double adv_ts = g_avcf.scheduled_adv_ts_sec.load(std::memory_order_relaxed);
    if (cur_item != sched_item) {
        triggered = true;
        reason = "item_advanced";
    } else if (tap_clear_deferred) {
        triggered = true;
        reason = "deferred_tap_clear";
    } else if (g_avcf.syms.item_get_current_time && g_avcf.syms.cmtime_get_seconds) {
        const CMTime cur_cm = g_avcf.syms.item_get_current_time(cur_item);
        if (cmtime_is_numeric(cur_cm)) {
            const double cur_sec = cmtime_to_seconds(cur_cm);
            if (std::isfinite(cur_sec) && adv_ts > 0.0) {
                cur_sec_for_prearm = cur_sec;
                // If user seeked backwards out of the JIT arming window, disarm back to kCMTimeInvalid
                // immediately so itemA returns to 100% clean stock single-player playback!
                if (cur_sec < adv_ts - 2.0) {
                    if (g_avcf.syms.item_set_advance_time_for_overlap) {
                        const CMTime kInvalid{};
                        g_avcf.syms.item_set_advance_time_for_overlap(cur_item, kInvalid);
                    }
                    if (TapFadeContext* ctx_a = lookup_tap_context_for_item(cur_item)) {
                        ctx_a->disarm();
                    }
                    disarm_next_item_tap(player, cur_item);
                    g_avcf.isolated_taps_handling_overlap.store(false, std::memory_order_release);
                    clear_prearm_deglitch_window();
                    set_retained_scheduled_item_a(nullptr);
                    g_avcf.scheduled_adv_ts_sec.store(0.0, std::memory_order_relaxed);
                    g_avcf.scheduled_blend_sec.store(0.0, std::memory_order_relaxed);
                    g_avcf.logger.enqueue("CTRL jit_disarmed_seek_back item=" + format_ptr(cur_item) +
                                          " cur=" + std::to_string(cur_sec) + "s adv_ts=" + std::to_string(adv_ts) + "s");
                    g_avcf.syms.cf_release(cur_item);
                    return false;
                }
                // Pre-arm isolated fade taps ~0.65s before natural adv_ts so itemA and itemB
                // NEVER share Apple's single tap and itemB is 100% loaded & ready!
                if (!taps_already_attached && cur_sec >= adv_ts - 0.65 && cur_sec < adv_ts + 0.50) {
                    const double delay_s = std::clamp(adv_ts - cur_sec, 0.0, 1.0);
                    attach_isolated_overlap_taps(player, cur_item, delay_s, sched_blend, "natural_prearm");
                    taps_already_attached = true;
                }
                if (cur_sec >= adv_ts - 0.10) {
                    triggered = true;
                    triggered_early = true;
                    reason = "reached_adv_ts";
                }
            }
        }
    }
    (void)cur_sec_for_prearm;
    g_avcf.syms.cf_release(cur_item);

    if (triggered) {
        if (!taps_already_attached) {
            void* item_a_for_tap = nullptr;
            {
                std::scoped_lock lk(g_avcf.overlap_state_mu);
                if (g_avcf.retained_scheduled_item_a && g_avcf.syms.cf_retain) {
                    item_a_for_tap = const_cast<void*>(g_avcf.syms.cf_retain(g_avcf.retained_scheduled_item_a));
                }
            }
            if (item_a_for_tap) {
                attach_isolated_overlap_taps(player, item_a_for_tap, 0.0, sched_blend, reason);
                g_avcf.syms.cf_release(item_a_for_tap);
            }
        }

        const std::uint64_t grace_ms = triggered_early ? 350u : 250u;
        const auto ms = static_cast<std::uint64_t>(std::clamp(sched_blend, 0.5, 24.0) * 1000.0) + grace_ms;

        // Atomically transfer ownership of CFRetain'd itemA from scheduled -> active.
        void* stale_active = nullptr;
        bool stale_active_defer = false;
        void* promoted_item_a = nullptr;
        {
            std::scoped_lock lk(g_avcf.overlap_state_mu);
            stale_active = g_avcf.retained_active_item_a;
            stale_active_defer = g_avcf.deferred_tap_clear_active || g_avcf.overlap_taps_attached_active;

            g_avcf.retained_active_item_a = g_avcf.retained_scheduled_item_a;
            g_avcf.deferred_tap_clear_active = g_avcf.deferred_tap_clear_scheduled;
            g_avcf.overlap_taps_attached_active = g_avcf.overlap_taps_attached_scheduled;
            g_avcf.retained_scheduled_item_a = nullptr;
            g_avcf.deferred_tap_clear_scheduled = false;
            g_avcf.overlap_taps_attached_scheduled = false;
            promoted_item_a = g_avcf.retained_active_item_a;
            if (stale_active && g_avcf.scheduled_locked_item_a == stale_active &&
                promoted_item_a != stale_active) {
                g_avcf.scheduled_locked_item_a = nullptr;
            }
        }
        if (stale_active) {
            release_overlap_item_and_deferred_tap(stale_active, stale_active_defer, "replaced_active");
        }

        g_avcf.scheduled_item_a.store(nullptr, std::memory_order_release);
        g_avcf.active_overlap_duration_ms.store(ms, std::memory_order_relaxed);
        g_avcf.active_overlap_last_diag_tick_ms.store(0u, std::memory_order_relaxed);
        g_avcf.active_overlap_seek_cancelled.store(false, std::memory_order_release);
        g_avcf.active_overlap_last_b_cur_sec.store(-1.0, std::memory_order_relaxed);
        g_avcf.active_overlap_last_b_tick_ms.store(0u, std::memory_order_relaxed);
        g_avcf.active_overlap_start_tick_ms.store(now_ms, std::memory_order_release);
        try {
            g_avcf.logger.enqueue(
                std::string("NATIVE_OVERLAP_ACTIVE reason=") + reason +
                " duration_ms=" + std::to_string(ms) +
                " itemA=" + format_ptr(promoted_item_a));
        } catch (...) {}
        progress_out = 0.0f;
        return true;
    }
    return false;
}

bool AvcfOverlapController::can_overlap_current_pair() const noexcept {
    if (!is_installed()) return false;
    CfGuard player_guard(copy_active_queue_player_retained());
    return query_can_overlap_pair(player_guard.ptr) == 1;
}

bool AvcfOverlapController::set_player_rate(float rate) {
    if (!is_installed()) return false;
    CfGuard player_guard(copy_active_queue_player_retained());
    void* player = player_guard.ptr;
    if (!player || !std::isfinite(rate)) {
        return false;
    }

    // CoreMedia!playeroverlap_SetRateCommon (0x1802051e1) unconditionally calls
    // playeroverlap_exitOutroForItem(player, canceled=1) on ANY SetRate while outroItem != nullptr!
    if (rate > 0.01f && g_avcf.active_overlap_start_tick_ms.load(std::memory_order_acquire) != 0u) {
        g_avcf.logger.enqueue("CTRL set_player_rate skipped: active FigPlayerOverlap (SetRate cancels outro)");
        return false;
    }

    // Prefer calling AVFoundationCF.dll's direct export to avoid re-entering our IAT hook.
    AvcfResolvedSymbols::PlayerSetRateFn fn = g_avcf.syms.player_set_rate;
    if (!fn) {
        fn = reinterpret_cast<AvcfResolvedSymbols::PlayerSetRateFn>(
            g_avcf.orig_player_set_rate.load(std::memory_order_acquire));
    }
    if (!fn) {
        return false;
    }

    const float clamped = std::clamp(rate, 0.0f, 2.0f);
    fn(player, clamped);
    g_avcf.last_player_rate.store(clamped, std::memory_order_relaxed);

    std::ostringstream oss;
    oss << "CTRL set_player_rate player=" << format_ptr(player)
        << " rate=" << std::fixed << std::setprecision(3) << clamped;
    g_avcf.logger.enqueue(oss.str());
    return true;
}

float AvcfOverlapController::get_player_rate() const noexcept {
    if (!is_installed()) return 0.0f;
    CfGuard player_guard(copy_active_queue_player_retained());
    void* player = player_guard.ptr;
    if (!player || !g_avcf.syms.player_get_rate) {
        return g_avcf.last_player_rate.load(std::memory_order_relaxed);
    }
    const float rate = g_avcf.syms.player_get_rate(player);
    return std::isfinite(rate) ? rate : 0.0f;
}

float AvcfOverlapController::get_player_volume() const noexcept {
    if (!is_installed()) return -1.0f;
    CfGuard player_guard(copy_active_queue_player_retained());
    void* player = player_guard.ptr;
    if (player && g_avcf.syms.player_get_volume) {
        const float v = g_avcf.syms.player_get_volume(player);
        if (std::isfinite(v) && v >= 0.0f && v <= 1.0f) {
            return v;
        }
    }
    return g_avcf.has_seen_player_volume.load(std::memory_order_acquire)
        ? g_avcf.last_player_volume.load(std::memory_order_relaxed)
        : -1.0f;
}

bool AvcfOverlapController::consume_volume_reassert_request() noexcept {
    return g_avcf.volume_reassert_pending.exchange(false, std::memory_order_acq_rel);
}

bool AvcfOverlapController::enforce_player_volume(bool force_nudge) noexcept {
    if (!is_installed()) return false;
    CfGuard player_guard(copy_active_queue_player_retained());
    void* player = player_guard.ptr;
    if (!player) return false;

    AvcfResolvedSymbols::PlayerSetVolumeFn set_fn = g_avcf.syms.player_set_volume;
    if (!set_fn) {
        set_fn = reinterpret_cast<AvcfResolvedSymbols::PlayerSetVolumeFn>(
            g_avcf.orig_player_set_volume.load(std::memory_order_acquire));
    }
    if (!set_fn) return false;

    float cur_v = -1.0f;
    if (g_avcf.syms.player_get_volume) {
        const float q = g_avcf.syms.player_get_volume(player);
        if (std::isfinite(q) && q >= 0.0f && q <= 1.0f) {
            cur_v = q;
        }
    }

    const bool have_saved = g_avcf.has_seen_player_volume.load(std::memory_order_acquire);
    const float saved_v = g_avcf.last_player_volume.load(std::memory_order_relaxed);

    float target_v = cur_v;
    if (!have_saved && cur_v >= 0.0f) {
        g_avcf.last_player_volume.store(cur_v, std::memory_order_relaxed);
        g_avcf.has_seen_player_volume.store(true, std::memory_order_release);
        target_v = cur_v;
    } else if (have_saved && saved_v >= 0.0f && saved_v <= 1.0f) {
        // If Apple Music created a fresh player/sink that defaulted to 1.00 while user had volume < 0.95
        // (and AVCFPlayerSetVolume was NOT called by the user), restore the user's saved volume!
        if (cur_v < 0.0f || (saved_v < 0.95f && cur_v > 0.99f)) {
            target_v = saved_v;
        } else {
            target_v = cur_v;
            g_avcf.last_player_volume.store(cur_v, std::memory_order_relaxed);
        }
    }

    if (target_v < 0.0f || target_v > 1.0f) {
        return false;
    }

    // Only nudge when user's in-app volume is below unity (< 0.995f); at 100% unity there's nothing to drop.
    if (target_v >= 0.995f) {
        return false;
    }

    // Coalesce rapid duplicate volume reassert calls within 120 ms so startup stays clean.
    const std::uint64_t now_vol_ms = GetTickCount64();
    const std::uint64_t prev_vol_ms = g_avcf.last_volume_enforced_tick_ms.load(std::memory_order_relaxed);
    if (prev_vol_ms > 0u && now_vol_ms >= prev_vol_ms && (now_vol_ms - prev_vol_ms) < 120u &&
        cur_v >= 0.0f && std::abs(cur_v - target_v) < 0.005f) {
        return false;
    }
    g_avcf.last_volume_enforced_tick_ms.store(now_vol_ms, std::memory_order_relaxed);

    if (force_nudge) {
        // Imperceptible 0.001f cache-bust nudge forces CoreMedia to re-push volume into WMF's audio sink
        // instead of short-circuiting "vol == cached_vol" while the fresh WMF sink blasts at 100%!
        const float nudge_v = (target_v >= 0.002f) ? (target_v - 0.001f) : (target_v + 0.001f);
        set_fn(player, std::clamp(nudge_v, 0.0f, 1.0f));
    }
    set_fn(player, target_v);

    try {
        std::ostringstream oss;
        oss << "CTRL enforce_player_volume player=" << format_ptr(player)
            << " cur=" << std::fixed << std::setprecision(4) << cur_v
            << " target=" << target_v
            << " nudge=" << (force_nudge ? "1" : "0");
        g_avcf.logger.enqueue(oss.str());
    } catch (...) {}
    return true;
}

AvcfSilentStartTelemetry AvcfOverlapController::silent_start_telemetry() const noexcept {
    AvcfSilentStartTelemetry t{};
    t.lead_item_gen = g_avcf.lead_item_gen.load(std::memory_order_acquire);
    t.lead_item_insert_tick_ms = g_avcf.lead_item_insert_tick_ms.load(std::memory_order_acquire);
    t.tap_prepare_tick_ms = g_avcf.lead_tap_prepare_tick_ms.load(std::memory_order_acquire);
    t.tap_first_process_tick_ms = g_avcf.lead_tap_first_process_tick_ms.load(std::memory_order_acquire);
    t.tap_last_audible_tick_ms = g_avcf.lead_tap_last_audible_tick_ms.load(std::memory_order_acquire);
    t.tap_last_peak = g_avcf.lead_tap_last_peak.load(std::memory_order_relaxed);
    t.overlap_active = (g_avcf.active_overlap_start_tick_ms.load(std::memory_order_acquire) != 0u);
    t.player_rate = get_player_rate();
    return t;
}

bool AvcfOverlapController::is_lead_item_audible() const noexcept {
    return g_avcf.lead_item_ever_audible.load(std::memory_order_acquire);
}

void AvcfOverlapController::notify_lead_item_audible() noexcept {
    g_avcf.lead_item_ever_audible.store(true, std::memory_order_release);
}

void AvcfOverlapController::log_probe_line(const std::string& line) const noexcept {
    if (!is_installed()) return;
    try {
        g_avcf.logger.enqueue(line);
    } catch (...) {}
}

bool AvcfOverlapController::wakeup_silent_start(double seek_target_sec, bool allow_seek) {
    if (!is_installed()) return false;
    if (g_avcf.active_overlap_start_tick_ms.load(std::memory_order_acquire) != 0u) {
        return false;
    }

    CfGuard player_guard(copy_active_queue_player_retained());
    void* player = player_guard.ptr;
    if (!player) return false;

    AvcfResolvedSymbols::PlayerSetRateFn set_rate_fn = g_avcf.syms.player_set_rate;
    if (!set_rate_fn) {
        set_rate_fn = reinterpret_cast<AvcfResolvedSymbols::PlayerSetRateFn>(
            g_avcf.orig_player_set_rate.load(std::memory_order_acquire));
    }
    if (!set_rate_fn) return false;

    float resume_rate = get_player_rate();
    if (!std::isfinite(resume_rate) || resume_rate < 0.1f || resume_rate > 2.0f) {
        resume_rate = 1.0f;
    }

    // Attempt 1 (allow_seek == false): Zero-Seek 25 ms rate-edge kick (no Seek(0), no TAP_REPREPARE cut!).
    // Attempt 2 (allow_seek == true): Last-resort fallback only if still 100% silent after Attempt 1.
    set_rate_fn(player, 0.0f);
    std::this_thread::sleep_for(std::chrono::milliseconds(allow_seek ? 60 : 25));

    bool seeked = false;
    if (allow_seek && std::isfinite(seek_target_sec) && seek_target_sec >= 0.0 &&
        g_avcf.syms.item_seek_to_time_with_tolerance) {
        CfGuard item_guard(copy_current_item_retained(player));
        if (item_guard.ptr) {
            const CMTime target = make_cmtime_seconds(seek_target_sec, 600);
            const CMTime zero = make_cmtime_seconds(0.0, 600);
            g_avcf.syms.item_seek_to_time_with_tolerance(item_guard.ptr, target, zero, zero);
            seeked = true;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }

    set_rate_fn(player, resume_rate);
    g_avcf.last_player_rate.store(resume_rate, std::memory_order_relaxed);
    static_cast<void>(enforce_player_volume(true));

    try {
        std::ostringstream oss;
        oss << "CTRL silent_start_wakeup player=" << format_ptr(player)
            << " mode=" << (allow_seek ? "seek-fallback" : "zero-seek-pulse")
            << " seek=" << std::fixed << std::setprecision(2) << seek_target_sec
            << "s seeked=" << (seeked ? "1" : "0")
            << " resume_rate=" << resume_rate;
        g_avcf.logger.enqueue(oss.str());
    } catch (...) {}
    return true;
}

bool AvcfOverlapController::read_live_playback_clock(
    double& pos_sec_out,
    double& dur_sec_out,
    float& rate_out) const noexcept {
    if (!is_installed() || !g_avcf.syms.item_get_current_time || !g_avcf.syms.cmtime_get_seconds) {
        return false;
    }
    CfGuard player_guard(copy_active_queue_player_retained());
    void* player = player_guard.ptr;
    if (!player) return false;

    CfGuard item_guard(copy_current_item_retained(player));
    void* item = item_guard.ptr;
    if (!item) return false;

    const CMTime cur_cm = g_avcf.syms.item_get_current_time(item);
    if (!cmtime_is_numeric(cur_cm)) return false;
    const double pos = cmtime_to_seconds(cur_cm);
    if (!std::isfinite(pos) || pos < 0.0) return false;

    double dur = 0.0;
    if (g_avcf.syms.item_get_duration) {
        const CMTime dur_cm = g_avcf.syms.item_get_duration(item);
        if (cmtime_is_numeric(dur_cm)) {
            const double d = cmtime_to_seconds(dur_cm);
            if (std::isfinite(d) && d > 0.0 && d < 86400.0) {
                dur = d;
            }
        }
    }

    float rate = g_avcf.last_player_rate.load(std::memory_order_relaxed);
    if (g_avcf.syms.player_get_rate) {
        const float r = g_avcf.syms.player_get_rate(player);
        if (std::isfinite(r) && r >= 0.0f && r <= 4.0f) {
            rate = r;
        }
    }

    pos_sec_out = pos;
    dur_sec_out = dur;
    rate_out = rate;
    return true;
}

bool AvcfOverlapController::cue_next_item_seconds(double cue_sec) {
    if (!is_installed()) return false;
    CfGuard player_guard(copy_active_queue_player_retained());
    void* player = player_guard.ptr;
    if (!player || !std::isfinite(cue_sec) || cue_sec < 0.0 ||
        !g_avcf.syms.queue_player_copy_current_items || !g_avcf.syms.cf_array_get_count ||
        !g_avcf.syms.cf_array_get_value_at_index || !g_avcf.syms.cf_release ||
        !g_avcf.syms.item_seek_to_time_with_tolerance) {
        return false;
    }

    void* items = g_avcf.syms.queue_player_copy_current_items(player);
    if (!items) return false;

    bool cued = false;
    void* next_item = nullptr;
    const std::intptr_t count = g_avcf.syms.cf_array_get_count(items);
    if (count >= 2) {
        next_item = const_cast<void*>(g_avcf.syms.cf_array_get_value_at_index(items, 1));
        if (next_item) {
            const double clamped = std::clamp(cue_sec, 0.0, 15.0);
            const CMTime target = make_cmtime_seconds(clamped, 600);
            const CMTime zero = make_cmtime_seconds(0.0, 600);
            g_avcf.syms.item_seek_to_time_with_tolerance(next_item, target, zero, zero);
            cued = true;

            std::ostringstream oss;
            oss << "CTRL cue_next_item_seconds player=" << format_ptr(player)
                << " next_item=" << format_ptr(next_item)
                << " cue=" << std::fixed << std::setprecision(3) << clamped << "s";
            g_avcf.logger.enqueue(oss.str());
        }
    }

    g_avcf.syms.cf_release(items);
    return cued;
}

void AvcfOverlapController::set_force_overlap_option(bool enabled) noexcept {
    g_avcf.force_overlap_option.store(enabled, std::memory_order_release);
}

AvcfQueuedTrackMeta AvcfOverlapController::copy_track_metadata(std::intptr_t queue_index) const {
    AvcfQueuedTrackMeta out{};
    if (!is_installed() || queue_index < 0) return out;

    CfGuard player_guard(copy_active_queue_player_retained());
    void* player = player_guard.ptr;
    const auto& s = g_avcf.syms;
    if (!player || !s.queue_player_copy_current_items || !s.cf_array_get_count ||
        !s.cf_array_get_value_at_index || !s.cf_release) {
        return out;
    }

    void* items = s.queue_player_copy_current_items(player);
    if (!items) return out;

    const std::intptr_t count = s.cf_array_get_count(items);
    if (queue_index < count) {
        void* item = const_cast<void*>(s.cf_array_get_value_at_index(items, queue_index));
        if (item) {
            // 1. Duration
            if (s.item_get_duration) {
                const CMTime dur = s.item_get_duration(item);
                if (cmtime_is_numeric(dur)) {
                    const double sec = cmtime_to_seconds(dur);
                    if (std::isfinite(sec) && sec > 0.0) {
                        out.duration_sec = sec;
                    }
                }
            }

            // 2. Dolby Atmos / Multichannel spatial state & live tap format
            if (s.item_is_rendering_spatial_audio && s.item_is_rendering_spatial_audio(item) != 0u) {
                out.is_atmos = true;
            }
            if (TapFadeContext* tap_ctx = lookup_tap_context_for_item(item)) {
                out.channels = tap_ctx->reported_channels.load(std::memory_order_acquire);
                out.sample_rate_hz = tap_ctx->reported_sample_rate.load(std::memory_order_acquire);
                if (out.channels >= 6u) {
                    out.is_atmos = true;
                }
            }

            // 3. Asset metadata (common + all Apple/iTunes/ID3/QuickTime formats + local file:// URL)
            if (s.item_get_asset) {
                // Get Rule: do NOT CFRelease asset!
                void* asset = s.item_get_asset(item);
                if (asset) {
                    // 3a. Local file:// URL (for direct Media Foundation full-track analysis of local files)
                    if (s.url_asset_copy_url) {
                        void* cf_url = s.url_asset_copy_url(asset);
                        if (cf_url) {
                            out.local_file_path = cfurl_to_local_file_path(cf_url);
                            s.cf_release(cf_url);
                        }
                    }

                    // 3b. Common metadata (title, artist, album, genre/type)
                    if (s.asset_copy_common_metadata && s.metadata_item_copy_common_key &&
                        s.metadata_item_copy_string_value) {
                        void* meta_array = s.asset_copy_common_metadata(asset);
                        if (meta_array) {
                            const std::intptr_t mcount = s.cf_array_get_count(meta_array);
                            const void* key_title = s.meta_common_key_title_ptr ? *s.meta_common_key_title_ptr : nullptr;
                            const void* key_artist = s.meta_common_key_artist_ptr ? *s.meta_common_key_artist_ptr : nullptr;
                            const void* key_album = s.meta_common_key_album_ptr ? *s.meta_common_key_album_ptr : nullptr;
                            const void* key_type = s.meta_common_key_type_ptr ? *s.meta_common_key_type_ptr : nullptr;

                            for (std::intptr_t i = 0; i < mcount; ++i) {
                                void* mitem = const_cast<void*>(s.cf_array_get_value_at_index(meta_array, i));
                                if (!mitem) continue;
                                void* ckey = s.metadata_item_copy_common_key(mitem);
                                if (!ckey) continue;

                                auto matches_key = [&](const void* target_cf, const char* fallback_name) -> bool {
                                    if (target_cf && g_avcf.cf_equal && g_avcf.cf_equal(ckey, target_cf) != 0u) {
                                        return true;
                                    }
                                    const std::string key_str = cfstring_to_utf8(ckey);
                                    return !key_str.empty() && key_str == fallback_name;
                                };

                                std::string* dest = nullptr;
                                if (out.title.empty() && matches_key(key_title, "title")) {
                                    dest = &out.title;
                                } else if (out.artist.empty() && matches_key(key_artist, "artist")) {
                                    dest = &out.artist;
                                } else if (out.album.empty() && matches_key(key_album, "albumName")) {
                                    dest = &out.album;
                                } else if (out.genre.empty() && matches_key(key_type, "type")) {
                                    dest = &out.genre;
                                }

                                if (dest) {
                                    void* sval = s.metadata_item_copy_string_value(mitem);
                                    if (sval) {
                                        *dest = cfstring_to_utf8(sval);
                                        s.cf_release(sval);
                                    }
                                }
                                s.cf_release(ckey);
                            }
                            s.cf_release(meta_array);
                        }
                    }

                    // 3c. Format-specific Apple/iTunes/ID3/QuickTime metadata:
                    //     iTunNORM (SoundCheck LUFS), tmpo/TBPM (BPM), trkn/TRCK (track#), genre
                    if (s.asset_copy_available_metadata_formats && s.asset_copy_metadata_for_format &&
                        s.metadata_item_copy_key) {
                        void* fmts = s.asset_copy_available_metadata_formats(asset);
                        if (fmts) {
                            const std::intptr_t fcount = std::min<std::intptr_t>(s.cf_array_get_count(fmts), 12);
                            for (std::intptr_t fi = 0; fi < fcount; ++fi) {
                                const void* fmt_cf = s.cf_array_get_value_at_index(fmts, fi);
                                if (!fmt_cf) continue;
                                void* fitems = s.asset_copy_metadata_for_format(asset, fmt_cf);
                                if (!fitems) continue;

                                const std::intptr_t icount = std::min<std::intptr_t>(s.cf_array_get_count(fitems), 96);
                                for (std::intptr_t ii = 0; ii < icount; ++ii) {
                                    void* mitem = const_cast<void*>(s.cf_array_get_value_at_index(fitems, ii));
                                    if (!mitem) continue;
                                    void* key_cf = s.metadata_item_copy_key(mitem);
                                    if (!key_cf) continue;

                                    std::string key_str = cfstring_to_utf8(key_cf);
                                    std::uint32_t key_fourcc = 0u;
                                    if (key_str.empty()) {
                                        std::int64_t num_key = 0;
                                        if (cfnumber_to_int64(key_cf, num_key)) {
                                            key_fourcc = static_cast<std::uint32_t>(num_key & 0xFFFFFFFFLL);
                                            key_str = fourcc_to_string(key_fourcc);
                                        }
                                    }
                                    s.cf_release(key_cf);
                                    if (key_str.empty()) continue;

                                    // Lowercase helper for case-insensitive key matching
                                    std::string kl = key_str;
                                    for (char& ch : kl) {
                                        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
                                    }

                                    // Apple Sound Check (iTunNORM) -> exact Apple-measured track LUFS!
                                    if (out.soundcheck_lufs <= -60.0 &&
                                        (kl.find("itunnorm") != std::string::npos ||
                                         kl.find("soundcheck") != std::string::npos) &&
                                        s.metadata_item_copy_string_value) {
                                        void* sval = s.metadata_item_copy_string_value(mitem);
                                        if (sval) {
                                            const std::string hex_norm = cfstring_to_utf8(sval);
                                            s.cf_release(sval);
                                            const double sc_lufs = parse_itunnorm_soundcheck_lufs(hex_norm);
                                            if (sc_lufs > -60.0) {
                                                out.soundcheck_lufs = sc_lufs;
                                            }
                                        }
                                    }

                                    // Apple/iTunes BPM tag (tmpo / TBPM / bpm)
                                    if (out.meta_bpm <= 0.0 &&
                                        (kl == "tmpo" || kl == "tbpm" || kl == "bpm" ||
                                         key_fourcc == 0x746D706Fu)) {
                                        double bpm_val = 0.0;
                                        if (s.metadata_item_copy_number_value) {
                                            void* nval = s.metadata_item_copy_number_value(mitem);
                                            if (nval) {
                                                static_cast<void>(cfnumber_to_double(nval, bpm_val));
                                                s.cf_release(nval);
                                            }
                                        }
                                        if (bpm_val <= 0.0 && s.metadata_item_copy_string_value) {
                                            void* sval = s.metadata_item_copy_string_value(mitem);
                                            if (sval) {
                                                const std::string sb = cfstring_to_utf8(sval);
                                                s.cf_release(sval);
                                                try {
                                                    if (!sb.empty()) bpm_val = std::stod(sb);
                                                } catch (...) {}
                                            }
                                        }
                                        if (std::isfinite(bpm_val) && bpm_val >= 45.0 && bpm_val <= 220.0) {
                                            out.meta_bpm = bpm_val;
                                        }
                                    }

                                    // Track number (trkn / TRCK) for consecutive same-album gapless detection
                                    if (out.track_number == 0u &&
                                        (kl == "trkn" || kl == "trck" || key_fourcc == 0x74726B6Eu)) {
                                        std::int64_t tn = 0;
                                        if (s.metadata_item_copy_number_value) {
                                            void* nval = s.metadata_item_copy_number_value(mitem);
                                            if (nval) {
                                                static_cast<void>(cfnumber_to_int64(nval, tn));
                                                s.cf_release(nval);
                                            }
                                        }
                                        if (tn <= 0 && s.metadata_item_copy_string_value) {
                                            void* sval = s.metadata_item_copy_string_value(mitem);
                                            if (sval) {
                                                const std::string st = cfstring_to_utf8(sval);
                                                s.cf_release(sval);
                                                try {
                                                    if (!st.empty()) tn = std::stoll(st);
                                                } catch (...) {}
                                            }
                                        }
                                        if (tn > 0 && tn <= 999) {
                                            out.track_number = static_cast<std::uint32_t>(tn);
                                        }
                                    }

                                    // Genre fallback (©gen / TCON / gnre)
                                    if (out.genre.empty() &&
                                        (kl == "tcon" || kl == "genre" || key_fourcc == 0xA967656Eu) &&
                                        s.metadata_item_copy_string_value) {
                                        void* sval = s.metadata_item_copy_string_value(mitem);
                                        if (sval) {
                                            out.genre = cfstring_to_utf8(sval);
                                            s.cf_release(sval);
                                        }
                                    }
                                }
                                s.cf_release(fitems);
                            }
                            s.cf_release(fmts);
                        }
                    }
                }
            }

            out.valid = !out.title.empty() || !out.artist.empty() || out.duration_sec > 0.0 ||
                        out.is_atmos || out.soundcheck_lufs > -60.0 || out.channels > 0u;
        }
    }

    s.cf_release(items);
    return out;
}

AvcfQueuedTrackMeta AvcfOverlapController::copy_up_next_metadata() const {
    return copy_track_metadata(1);
}

void AvcfOverlapController::set_multichannel_prefer_stereo(bool prefer_stereo) noexcept {
    if (!is_installed()) return;
    const auto& s = g_avcf.syms;
    if (!s.player_set_multichannel_strategy) return;

    const int desired = prefer_stereo ? 1 : 0;
    if (g_avcf.last_multichannel_strategy.load(std::memory_order_acquire) == desired) {
        return;
    }

    const void* strat_cf = prefer_stereo
        ? (s.multichannel_strategy_prefer_stereo_ptr ? *s.multichannel_strategy_prefer_stereo_ptr : nullptr)
        : (s.multichannel_strategy_match_device_ptr ? *s.multichannel_strategy_match_device_ptr : nullptr);
    if (!strat_cf) return;

    CfGuard player_guard(copy_active_queue_player_retained());
    if (!player_guard.ptr) return;

    s.player_set_multichannel_strategy(player_guard.ptr, strat_cf);
    g_avcf.last_multichannel_strategy.store(desired, std::memory_order_release);
    try {
        g_avcf.logger.enqueue(
            std::string("CTRL set_multichannel_strategy player=") + format_ptr(player_guard.ptr) +
            " mode=" + (prefer_stereo ? "PreferStereo" : "MatchDevice"));
    } catch (...) {}
}

AvcfProbeSnapshot AvcfOverlapController::snapshot() const noexcept {
    AvcfProbeSnapshot s{};
    s.installed = is_installed();
    s.has_active_queue_player = has_active_queue_player();
    s.apple_called_set_audio_tap = g_avcf.apple_called_set_audio_tap.load(std::memory_order_acquire);
    s.supports_overlap_option_seen = g_avcf.supports_overlap_option_seen.load(std::memory_order_acquire);
    s.patched_iat_count = g_avcf.patched_iat_count.load(std::memory_order_acquire);
    s.queue_depth = g_avcf.queue_depth.load(std::memory_order_relaxed);
    s.last_item_duration_sec = g_avcf.last_item_duration_sec.load(std::memory_order_relaxed);
    s.last_item_current_sec = g_avcf.last_item_current_sec.load(std::memory_order_relaxed);
    s.last_advance_time_sec = g_avcf.last_advance_time_sec.load(std::memory_order_relaxed);
    s.last_player_rate = g_avcf.last_player_rate.load(std::memory_order_relaxed);
    s.hook_event_count = g_avcf.hook_event_count.load(std::memory_order_relaxed);
    return s;
}

const AvcfResolvedSymbols& AvcfOverlapController::symbols() const noexcept {
    return g_avcf.syms;
}

} // namespace betteram::runtime
