#include "betteram/core/visual_host.hpp"
#include "test_framework.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <thread>

using namespace betteram::core;

namespace {

// Thread-affine fake WinUI surface adapter proving zero cross-thread access and zero RequestedTheme flips.
class FakeWinUiAdapter final : public IXamlSurfaceAdapter {
public:
    explicit FakeWinUiAdapter(std::thread::id owner) : owner_(owner) {}

    std::thread::id owner_thread_id() const noexcept override { return owner_; }

    void seed_property(std::uint64_t node_id, std::string property_key, Rgba8 initial) {
        props_[{node_id, std::move(property_key)}] = initial;
    }

    std::optional<Rgba8> current_color(std::uint64_t node_id, const std::string& prop) const {
        const auto it = props_.find({node_id, prop});
        if (it == props_.end()) return std::nullopt;
        return it->second;
    }

    std::optional<Rgba8> read_brush_color(std::uint64_t node_id, std::string_view property_key) override {
        BETTERAM_CHECK(std::this_thread::get_id() == owner_);
        const auto it = props_.find({node_id, std::string(property_key)});
        if (it == props_.end()) return std::nullopt;
        return it->second;
    }

    bool write_brush_color(std::uint64_t node_id, std::string_view property_key, Rgba8 color) override {
        BETTERAM_CHECK(std::this_thread::get_id() == owner_);
        props_[{node_id, std::string(property_key)}] = color;
        return true;
    }

    bool restore_brush_color(std::uint64_t node_id, std::string_view property_key, Rgba8 original_color) override {
        BETTERAM_CHECK(std::this_thread::get_id() == owner_);
        props_[{node_id, std::string(property_key)}] = original_color;
        return true;
    }

private:
    std::thread::id owner_;
    std::map<std::pair<std::uint64_t, std::string>, Rgba8> props_;
};

// Minimal real-thread DispatcherQueue simulator.
class DedicatedUiThread {
public:
    DedicatedUiThread() {
        thread_ = std::thread([this] { run(); });
        std::unique_lock lk(mu_);
        cv_.wait(lk, [this] { return ready_; });
    }

    ~DedicatedUiThread() {
        {
            std::scoped_lock lk(mu_);
            stop_ = true;
        }
        cv_.notify_all();
        if (thread_.joinable()) thread_.join();
    }

    std::thread::id id() const noexcept { return id_; }

    void run_sync(std::function<void()> fn) {
        std::mutex done_mu;
        std::condition_variable done_cv;
        bool done = false;
        {
            std::scoped_lock lk(mu_);
            queue_.push_back([&] {
                fn();
                {
                    std::scoped_lock dlk(done_mu);
                    done = true;
                }
                done_cv.notify_one();
            });
        }
        cv_.notify_one();
        std::unique_lock dlk(done_mu);
        done_cv.wait(dlk, [&] { return done; });
    }

private:
    void run() {
        id_ = std::this_thread::get_id();
        {
            std::scoped_lock lk(mu_);
            ready_ = true;
        }
        cv_.notify_all();

        for (;;) {
            std::function<void()> task;
            {
                std::unique_lock lk(mu_);
                cv_.wait(lk, [this] { return stop_ || !queue_.empty(); });
                if (stop_ && queue_.empty()) break;
                task = std::move(queue_.front());
                queue_.pop_front();
            }
            if (task) task();
        }
    }

    std::thread thread_;
    std::thread::id id_{};
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<std::function<void()>> queue_;
    bool ready_{false};
    bool stop_{false};
};

} // namespace

BETTERAM_TEST(presence_controller_guarantees_zero_gpu_frames_when_unseen_or_paused) {
    PresenceController presence;
    presence.set_global_flags(/*playback=*/true, /*reduced_motion=*/false, /*battery_saver=*/false);

    // No window visible -> 0 GPU animation, 0 UI tick
    BETTERAM_CHECK(!presence.any_window_seen());
    BETTERAM_CHECK(!presence.should_animate_gpu());
    BETTERAM_CHECK(!presence.should_tick_ui());

    // Main window visible & unoccluded -> animate!
    presence.update_window(WindowKind::Main, PresenceInput{
        .window_visible = true,
        .window_minimized = false,
        .window_occluded = false,
        .on_current_desktop = true,
    });
    BETTERAM_CHECK(presence.any_window_seen());
    BETTERAM_CHECK(presence.should_animate_gpu());

    // Covered by a game / full-screen browser -> 0 GPU frames
    presence.update_window(WindowKind::Main, PresenceInput{
        .window_visible = true,
        .window_minimized = false,
        .window_occluded = true,
        .on_current_desktop = true,
    });
    BETTERAM_CHECK(!presence.any_window_seen());
    BETTERAM_CHECK(!presence.should_animate_gpu());

    // Visible MiniPlayer on current desktop wakes GPU even while Main is occluded
    presence.update_window(WindowKind::MiniPlayer, PresenceInput{
        .window_visible = true,
        .window_minimized = false,
        .window_occluded = false,
        .on_current_desktop = true,
    });
    BETTERAM_CHECK(presence.should_animate_gpu());

    // Pause playback -> GPU stops immediately, static UI still ticks
    presence.set_global_flags(/*playback=*/false, /*reduced_motion=*/false, /*battery_saver=*/false);
    BETTERAM_CHECK(!presence.should_animate_gpu());
    BETTERAM_CHECK(presence.should_tick_ui());

    // Playing + reduced motion -> GPU animations stay stopped
    presence.set_global_flags(/*playback=*/true, /*reduced_motion=*/true, /*battery_saver=*/false);
    BETTERAM_CHECK(!presence.should_animate_gpu());

    // Playing + battery saver -> GPU animations stay stopped
    presence.set_global_flags(/*playback=*/true, /*reduced_motion=*/false, /*battery_saver=*/true);
    BETTERAM_CHECK(!presence.should_animate_gpu());
}

BETTERAM_TEST(multi_thread_50x_theme_swap_soak_and_exact_restore) {
    DedicatedUiThread main_ui;
    DedicatedUiThread mini_ui;

    auto main_adapter = std::make_shared<FakeWinUiAdapter>(main_ui.id());
    auto mini_adapter = std::make_shared<FakeWinUiAdapter>(mini_ui.id());

    const Rgba8 orig_canvas{30, 30, 30, 255};
    const Rgba8 orig_surface{42, 42, 42, 255};
    const Rgba8 orig_text{255, 255, 255, 255};

    WindowVisualHost main_host(WindowKind::Main, main_adapter);
    WindowVisualHost mini_host(WindowKind::MiniPlayer, mini_adapter);
    main_host.set_bindings(default_zone_bindings());
    mini_host.set_bindings(default_zone_bindings());

    // Cross-thread call from test thread must be rejected and counted
    BETTERAM_CHECK(!main_host.flush_on_ui_thread());
    BETTERAM_CHECK_EQ(main_host.stats().cross_thread_violations, 1ULL);

    main_ui.run_sync([&] {
        main_adapter->seed_property(1, "Background", orig_canvas);
        main_adapter->seed_property(2, "Background", orig_surface);
        main_adapter->seed_property(3, "Foreground", orig_text);
        BETTERAM_CHECK(main_host.on_node_mounted({1, "shell.window"}));
        BETTERAM_CHECK(main_host.on_node_mounted({2, "playbar.surface"}));
        BETTERAM_CHECK(main_host.on_node_mounted({3, "playbar.artist"}));
    });

    const ThemeSpec atelier = make_atelier_theme_spec();

    // 50 rapid Light/Dark theme swaps across MainWindow and repeatedly opened/closed MiniPlayer
    for (std::uint64_t rev = 1; rev <= 50; ++rev) {
        const ColorScheme scheme = (rev % 2 == 0) ? ColorScheme::Light : ColorScheme::Dark;
        const auto compiled = compile_theme(atelier, scheme, std::nullopt, rev);
        BETTERAM_CHECK(compiled.ok());

        main_host.publish_snapshot(compiled.snapshot);
        mini_host.publish_snapshot(compiled.snapshot);

        main_ui.run_sync([&] { BETTERAM_CHECK(main_host.flush_on_ui_thread()); });

        mini_ui.run_sync([&] {
            if (rev % 5 == 1) {
                mini_adapter->seed_property(100, "Background", orig_surface);
                mini_adapter->seed_property(101, "Foreground", orig_text);
                BETTERAM_CHECK(mini_host.on_node_mounted({100, "mini.surface"}));
                BETTERAM_CHECK(mini_host.on_node_mounted({101, "mini.artist"}));
            }
            BETTERAM_CHECK(mini_host.flush_on_ui_thread());
            if (rev % 5 == 0) {
                BETTERAM_CHECK(mini_host.clear_and_restore_on_ui_thread());
                BETTERAM_CHECK_EQ(*mini_adapter->current_color(100, "Background"), orig_surface);
                BETTERAM_CHECK(mini_host.on_node_unmounted(100));
                BETTERAM_CHECK(mini_host.on_node_unmounted(101));
            }
        });
    }

    // Re-flushing the exact same snapshot performs zero redundant writes
    const auto writes_before = main_host.stats().writes_performed;
    main_ui.run_sync([&] { BETTERAM_CHECK(main_host.flush_on_ui_thread()); });
    BETTERAM_CHECK_EQ(main_host.stats().writes_performed, writes_before);

    // Clearing theme restores 100% of original WinUI colors cleanly
    main_host.publish_snapshot(nullptr);
    main_ui.run_sync([&] {
        BETTERAM_CHECK(main_host.flush_on_ui_thread());
        BETTERAM_CHECK_EQ(*main_adapter->current_color(1, "Background"), orig_canvas);
        BETTERAM_CHECK_EQ(*main_adapter->current_color(2, "Background"), orig_surface);
        BETTERAM_CHECK_EQ(*main_adapter->current_color(3, "Foreground"), orig_text);
    });
    BETTERAM_CHECK_EQ(main_host.stats().nodes_restored, 3ULL);
    BETTERAM_CHECK_EQ(mini_host.stats().cross_thread_violations, 0ULL);
}

int main() {
    return betteram::test::run_all("betteram_test_visual_host");
}
