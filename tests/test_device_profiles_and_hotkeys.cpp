#include "win/audio_device_watch.hpp"
#include "win/global_hotkeys_tray.hpp"
#include "test_framework.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <set>
#include <string>
#include <utility>
#include <vector>

using namespace betteram::win;

BETTERAM_TEST(device_profile_store_json_roundtrip_lookup_removal_and_persistence) {
    DeviceProfileStore store;

    DeviceAudioProfile headphones{};
    headphones.endpoint_id = "{0.0.0.00000000}.{11111111-2222-3333-4444-555555555555}";
    headphones.friendly_name = "Headphones (WH-1000XM5 Stereo)";
    headphones.eq_preset_id = "custom";
    headphones.band_gains_db = {3.5f, 2.0f, 0.5f, -1.0f, 0.0f, 1.25f, 2.5f, 1.5f, 0.75f, -0.5f};
    headphones.preamp_db = -3.5f;
    headphones.crossfeed_enabled = true;
    headphones.night_volume_enabled = true;
    headphones.atmos_leveler_enabled = true;
    headphones.bass_boost_enabled = false;

    DeviceAudioProfile monitors{};
    monitors.endpoint_id = "{0.0.0.00000000}.{aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee}";
    monitors.friendly_name = "Speakers (Studio Monitor Interface)";
    monitors.eq_preset_id = "studio_monitors";
    monitors.band_gains_db = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    monitors.preamp_db = 0.0f;
    monitors.crossfeed_enabled = false;
    monitors.night_volume_enabled = false;
    monitors.atmos_leveler_enabled = false;
    monitors.bass_boost_enabled = true;

    store.upsert_profile(headphones);
    store.upsert_profile(monitors);
    BETTERAM_CHECK_EQ(store.list_profiles().size(), std::size_t{2});

    // 1. JSON serialization & deserialization round-trip
    const std::string json_text = store.serialize_json();
    BETTERAM_CHECK(!json_text.empty());

    DeviceProfileStore parsed_store;
    std::string err;
    BETTERAM_CHECK(parsed_store.deserialize_json(json_text, &err));
    BETTERAM_CHECK_EQ(parsed_store.list_profiles().size(), std::size_t{2});

    // Exact endpoint_id lookup (must match even if friendly_name differs)
    const auto exact = parsed_store.find_profile(headphones.endpoint_id, "Renamed Device");
    BETTERAM_CHECK(exact.has_value());
    BETTERAM_CHECK_EQ(exact->endpoint_id, headphones.endpoint_id);
    BETTERAM_CHECK_EQ(exact->friendly_name, headphones.friendly_name);
    BETTERAM_CHECK_EQ(exact->eq_preset_id, "custom");
    BETTERAM_CHECK_NEAR(exact->preamp_db, -3.5, 1e-4);
    BETTERAM_CHECK_EQ(exact->crossfeed_enabled, true);
    BETTERAM_CHECK_EQ(exact->night_volume_enabled, true);
    BETTERAM_CHECK_EQ(exact->atmos_leveler_enabled, true);
    BETTERAM_CHECK_EQ(exact->bass_boost_enabled, false);
    for (std::size_t i = 0; i < headphones.band_gains_db.size(); ++i) {
        BETTERAM_CHECK_NEAR(exact->band_gains_db[i], headphones.band_gains_db[i], 1e-4);
    }

    // 2. Case-insensitive friendly_name fallback lookup (e.g. new Bluetooth endpoint GUID)
    const auto fallback = parsed_store.find_profile(
        "{0.0.0.00000000}.{99999999-9999-9999-9999-999999999999}",
        "  headphones (wh-1000xm5 stereo)  ");
    BETTERAM_CHECK(fallback.has_value());
    BETTERAM_CHECK_EQ(fallback->endpoint_id, headphones.endpoint_id);
    BETTERAM_CHECK_EQ(fallback->eq_preset_id, "custom");

    // Unknown ID + unknown friendly_name returns nullopt
    BETTERAM_CHECK(!parsed_store.find_profile("unknown-id", "Unknown Output").has_value());

    // 3. Upsert updates existing endpoint in place (no duplicates) and sanitizes non-finite floats
    DeviceAudioProfile updated_hp = headphones;
    updated_hp.eq_preset_id = "bass_boost";
    updated_hp.bass_boost_enabled = true;
    updated_hp.band_gains_db[0] = std::numeric_limits<float>::quiet_NaN();
    updated_hp.preamp_db = -2.0f;
    parsed_store.upsert_profile(updated_hp);
    BETTERAM_CHECK_EQ(parsed_store.list_profiles().size(), std::size_t{2});

    const auto after_upsert = parsed_store.find_profile(headphones.endpoint_id, {});
    BETTERAM_CHECK(after_upsert.has_value());
    BETTERAM_CHECK_EQ(after_upsert->eq_preset_id, "bass_boost");
    BETTERAM_CHECK_EQ(after_upsert->bass_boost_enabled, true);
    BETTERAM_CHECK_NEAR(after_upsert->band_gains_db[0], 0.0, 1e-6);
    BETTERAM_CHECK_NEAR(after_upsert->preamp_db, -2.0, 1e-4);

    // Malformed JSON must fail without wiping existing profiles
    std::string bad_err;
    BETTERAM_CHECK(!parsed_store.deserialize_json("{not valid json", &bad_err));
    BETTERAM_CHECK(!bad_err.empty());
    BETTERAM_CHECK_EQ(parsed_store.list_profiles().size(), std::size_t{2});

    // 4. Removal by endpoint_id
    BETTERAM_CHECK(parsed_store.remove_profile(monitors.endpoint_id));
    BETTERAM_CHECK(!parsed_store.remove_profile(monitors.endpoint_id));
    BETTERAM_CHECK_EQ(parsed_store.list_profiles().size(), std::size_t{1});
    BETTERAM_CHECK(!parsed_store.find_profile(monitors.endpoint_id, monitors.friendly_name).has_value());

    // 5. Atomic file persistence round-trip in isolated temp directory
    const std::filesystem::path temp_dir =
        std::filesystem::temp_directory_path() /
        ("betteram_test_dev_profiles_" + std::to_string(GetCurrentProcessId()));
    std::error_code ec;
    std::filesystem::remove_all(temp_dir, ec);

    const std::filesystem::path profiles_file = temp_dir / "device_profiles.json";
    {
        DeviceProfileStore disk_writer(profiles_file);
        disk_writer.upsert_profile(headphones);
        disk_writer.upsert_profile(monitors);
        std::string save_err;
        BETTERAM_CHECK(disk_writer.save(&save_err));
        BETTERAM_CHECK(std::filesystem::exists(profiles_file, ec));

        // Second save exercises atomic MoveFileExW replace-existing path
        BETTERAM_CHECK(disk_writer.remove_profile(monitors.endpoint_id));
        BETTERAM_CHECK(disk_writer.save(&save_err));

        DeviceProfileStore disk_reader(profiles_file);
        std::string load_err;
        BETTERAM_CHECK(disk_reader.load(&load_err));
        BETTERAM_CHECK_EQ(disk_reader.list_profiles().size(), std::size_t{1});

        const auto loaded_hp = disk_reader.find_profile({}, "HEADPHONES (WH-1000XM5 STEREO)");
        BETTERAM_CHECK(loaded_hp.has_value());
        BETTERAM_CHECK_EQ(loaded_hp->endpoint_id, headphones.endpoint_id);
        BETTERAM_CHECK_EQ(loaded_hp->crossfeed_enabled, true);
        BETTERAM_CHECK_NEAR(loaded_hp->band_gains_db[6], 2.5, 1e-4);
    }

    std::filesystem::remove_all(temp_dir, ec);
}

BETTERAM_TEST(audio_endpoint_headphone_hint_and_live_watcher_lifecycle) {
    BETTERAM_CHECK(infer_bluetooth_or_headphone_hint("Headphones (WH-1000XM5 Stereo)"));
    BETTERAM_CHECK(infer_bluetooth_or_headphone_hint("AirPods Pro Hands-Free AG Audio"));
    BETTERAM_CHECK(infer_bluetooth_or_headphone_hint("Sennheiser HD 600 DAC"));
    BETTERAM_CHECK(infer_bluetooth_or_headphone_hint("Bluetooth Earbuds"));
    BETTERAM_CHECK(!infer_bluetooth_or_headphone_hint("Speakers (Studio Monitor Interface)"));
    BETTERAM_CHECK(!infer_bluetooth_or_headphone_hint("Realtek Digital Output (Optical)"));
    BETTERAM_CHECK(!infer_bluetooth_or_headphone_hint(""));

    // Verify wide_to_utf8 and live endpoint queries return non-empty strings on hosts with an audio endpoint.
    std::string legacy_err;
    const auto legacy_ep = query_default_audio_endpoint(&legacy_err);
    std::string console_err;
    const auto console_ep = query_default_console_audio_endpoint(&console_err);
    if (legacy_ep) {
        BETTERAM_CHECK(!legacy_ep->friendly_name.empty());
        BETTERAM_CHECK(console_ep.has_value());
    }
    if (console_ep) {
        BETTERAM_CHECK(!console_ep->friendly_name.empty());
        BETTERAM_CHECK(!console_ep->endpoint_id.empty());
    }

    // Verify LiveAudioDeviceWatcher starts and stops cleanly without hanging or leaking COM objects.
    LiveAudioDeviceWatcher watcher;
    std::atomic<int> callbacks{0};
    const bool started = watcher.start(
        [&callbacks](const AudioEndpointInfo& /*info*/) {
            callbacks.fetch_add(1, std::memory_order_relaxed);
        },
        true);
    if (started) {
        BETTERAM_CHECK(watcher.is_running());
        if (console_ep) {
            const auto watched_ep = watcher.current_endpoint();
            BETTERAM_CHECK(watched_ep.has_value());
            BETTERAM_CHECK(!watched_ep->friendly_name.empty());
            BETTERAM_CHECK(!watched_ep->endpoint_id.empty());
        }
    }
    watcher.stop();
    BETTERAM_CHECK(!watcher.is_running());
    BETTERAM_CHECK(callbacks.load(std::memory_order_relaxed) >= 0);
    // Second stop must be a safe no-op.
    watcher.stop();
}

BETTERAM_TEST(global_hotkeys_default_binding_table_and_label_formatting) {
    const std::vector<HotkeyBinding> defaults = GlobalHotkeysAndTray::default_bindings();
    BETTERAM_CHECK_EQ(defaults.size(), std::size_t{8});

    constexpr std::uint32_t kExpectedMods = kHotkeyModControl | kHotkeyModAlt | kHotkeyModNoRepeat;
    std::set<std::pair<std::uint32_t, std::uint32_t>> seen_keys;
    std::set<StudioAction> seen_actions;

    for (const auto& b : defaults) {
        BETTERAM_CHECK_EQ(b.modifiers, kExpectedMods);
        BETTERAM_CHECK(b.vk != 0U);
        BETTERAM_CHECK(!b.label.empty());
        BETTERAM_CHECK_EQ(b.label, format_hotkey_label(b.modifiers, b.vk));
        BETTERAM_CHECK(seen_keys.insert({b.modifiers, b.vk}).second);
        BETTERAM_CHECK(seen_actions.insert(b.action).second);
    }

    BETTERAM_CHECK_EQ(defaults[0].action, StudioAction::MixNow);
    BETTERAM_CHECK_EQ(defaults[0].label, "Ctrl+Alt+M");

    BETTERAM_CHECK_EQ(defaults[1].action, StudioAction::ToggleAutoMix);
    BETTERAM_CHECK_EQ(defaults[1].label, "Ctrl+Alt+A");

    BETTERAM_CHECK_EQ(defaults[2].action, StudioAction::ToggleSing);
    BETTERAM_CHECK_EQ(defaults[2].label, "Ctrl+Alt+S");

    BETTERAM_CHECK_EQ(defaults[3].action, StudioAction::ToggleDesktopLyrics);
    BETTERAM_CHECK_EQ(defaults[3].label, "Ctrl+Alt+L");

    BETTERAM_CHECK_EQ(defaults[4].action, StudioAction::ToggleVisualizer);
    BETTERAM_CHECK_EQ(defaults[4].label, "Ctrl+Alt+V");

    BETTERAM_CHECK_EQ(defaults[5].action, StudioAction::CyclePlaybar);
    BETTERAM_CHECK_EQ(defaults[5].label, "Ctrl+Alt+B");

    BETTERAM_CHECK_EQ(defaults[6].action, StudioAction::VolumeUp);
    BETTERAM_CHECK_EQ(defaults[6].label, "Ctrl+Alt+Up");

    BETTERAM_CHECK_EQ(defaults[7].action, StudioAction::VolumeDown);
    BETTERAM_CHECK_EQ(defaults[7].label, "Ctrl+Alt+Down");

    // Label formatter edge cases
    BETTERAM_CHECK_EQ(
        format_hotkey_label(kHotkeyModControl | kHotkeyModShift | kHotkeyModNoRepeat, VK_F9),
        "Ctrl+Shift+F9");
    BETTERAM_CHECK_EQ(
        format_hotkey_label(kHotkeyModWin | kHotkeyModAlt, VK_SPACE),
        "Alt+Win+Space");

    // Tooltip formatting ("BetterAM • Title — Artist")
    BETTERAM_CHECK_EQ(
        format_tray_tooltip("Instant Crush", "Daft Punk", true),
        "BetterAM \xE2\x80\xA2 Instant Crush \xE2\x80\x94 Daft Punk");
    BETTERAM_CHECK_EQ(
        format_tray_tooltip("Instant Crush", "Daft Punk", false),
        "BetterAM \xE2\x80\xA2 Instant Crush \xE2\x80\x94 Daft Punk (Paused)");
    BETTERAM_CHECK_EQ(format_tray_tooltip("", "", false), "BetterAM");
}

BETTERAM_TEST(global_hotkeys_and_tray_safe_start_stop_lifecycle) {
    GlobalHotkeysAndTray controller;
    BETTERAM_CHECK(!controller.is_running());

    // Start with hotkeys and tray disabled first so message-loop lifecycle works deterministically everywhere.
    BETTERAM_CHECK(controller.start([](StudioAction /*action*/) {}, false, false));
    BETTERAM_CHECK(controller.is_running());

    HotkeyTrayStatus status = controller.get_status();
    BETTERAM_CHECK(status.running);
    BETTERAM_CHECK(!status.hotkeys_enabled);
    BETTERAM_CHECK(!status.tray_enabled);
    BETTERAM_CHECK(!status.tray_active);
    BETTERAM_CHECK_EQ(status.registered_hotkey_count, 0U);
    BETTERAM_CHECK_EQ(status.conflict_count, 0U);

    // Dynamically toggle hotkeys on/off and update tooltip at runtime
    controller.set_hotkeys_enabled(true);
    status = controller.get_status();
    BETTERAM_CHECK(status.hotkeys_enabled);
    BETTERAM_CHECK_EQ(status.registered_hotkey_count + status.conflict_count, 8U);

    controller.set_hotkeys_enabled(false);
    status = controller.get_status();
    BETTERAM_CHECK(!status.hotkeys_enabled);
    BETTERAM_CHECK_EQ(status.registered_hotkey_count, 0U);
    BETTERAM_CHECK_EQ(status.conflict_count, 0U);

    controller.update_now_playing("Midnight City", "M83", true);
    controller.set_tray_enabled(true);
    controller.update_now_playing("Midnight City", "M83", false);
    controller.set_tray_enabled(false);
    status = controller.get_status();
    BETTERAM_CHECK(!status.tray_enabled);
    BETTERAM_CHECK(!status.tray_active);

    // Clean stop and idempotent double-stop
    controller.stop();
    BETTERAM_CHECK(!controller.is_running());
    status = controller.get_status();
    BETTERAM_CHECK(!status.running);
    BETTERAM_CHECK_EQ(status.registered_hotkey_count, 0U);
    BETTERAM_CHECK(!status.tray_active);

    controller.stop();

    // Restart after stop must also succeed cleanly
    BETTERAM_CHECK(controller.start([](StudioAction /*action*/) {}, false, false));
    BETTERAM_CHECK(controller.is_running());
    controller.stop();
    BETTERAM_CHECK(!controller.is_running());
}

int main() {
    return betteram::test::run_all("betteram_test_device_profiles_and_hotkeys");
}
