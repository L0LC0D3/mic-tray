#include "app.hpp"
#include "platform.hpp"

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

namespace {
enum {
    ID_MUTE = 1,
    ID_SETTINGS,
    ID_AUTOSTART,
    ID_EXIT,
    ID_VOL_0 = 10,
    ID_VOL_25,
    ID_VOL_50,
    ID_VOL_75,
    ID_VOL_100,
    ID_DEVICE_BASE = 1000
};

int pct(float v) {
    if (!std::isfinite(v)) return 0;
    return static_cast<int>(std::round(std::clamp(v, 0.f, 1.f) * 100.f));
}

std::string default_name(Audio& audio) {
    for (const auto& d : audio.devices()) {
        if (d.is_default) return d.name;
    }
    return "Microphone";
}

std::string default_id(Audio& audio) {
    for (const auto& d : audio.devices()) {
        if (d.is_default) return d.id;
    }
    return {};
}

const MicDevice* find_dev(const std::vector<MicDevice>& devices, const std::string& id) {
    for (const auto& d : devices) {
        if (d.id == id) return &d;
    }
    return nullptr;
}

std::string osd_name(const std::vector<MicDevice>& devices, const std::string& id) {
    const MicDevice* d = find_dev(devices, id);
    std::string name = d ? d->name : "Microphone";
    if (name.size() > 20) name = name.substr(0, 19) + "...";
    return name;
}
} // namespace

int App::run() {
    audio_ = create_audio();
    tray_ = create_tray();
    audio_->set_on_change([this] { tray_->invoke([this] {
        handle_failover();
        refresh_icon();
        rebuild_menu();
    }); });
    audio_->set_on_level([this] { tray_->invoke([this] { refresh_icon(); }); });
    tray_->set_on_click([this] { toggle_mute(); });
    tray_->set_on_scroll([this](int delta) { adjust_volume(delta); });
    tray_->set_on_menu([this](int id) { on_menu(id); });
    tray_->set_on_menu_open([this] { rebuild_menu(); });
    handle_failover();
    refresh_icon();
    rebuild_menu();
    return tray_->run_loop();
}

void App::refresh_icon() {
    const bool avail = audio_->available();
    const bool muted = avail && audio_->muted();
    const float vol = avail ? audio_->volume() : 0.f;
    const float peak = (avail && !muted) ? audio_->peak() : 0.f;
    tray_->set_icon(muted, peak, avail);
    std::string tip;
    if (!avail) {
        tip = "No microphone";
    } else if (muted) {
        tip = "Mic muted - " + default_name(*audio_);
    } else {
        tip = "Mic " + default_name(*audio_) + " - " + std::to_string(pct(vol)) + "%";
    }
    tray_->set_tooltip(tip);
}

void App::rebuild_menu() {
    const bool avail = audio_->available();
    const bool muted = avail && audio_->muted();
    const float vol = avail ? audio_->volume() : 0.f;
    const int p = pct(vol);
    std::vector<MenuItem> items;
    items.push_back({MenuItem::Check, muted ? "Unmute microphone" : "Mute microphone", ID_MUTE, muted, avail, {}});
    MenuItem vol_menu{MenuItem::Submenu, "Volume", 0, false, avail, {}};
    vol_menu.children.push_back({MenuItem::Radio, "100%", ID_VOL_100, p > 87, avail, {}});
    vol_menu.children.push_back({MenuItem::Radio, "75%", ID_VOL_75, p > 62 && p <= 87, avail, {}});
    vol_menu.children.push_back({MenuItem::Radio, "50%", ID_VOL_50, p > 37 && p <= 62, avail, {}});
    vol_menu.children.push_back({MenuItem::Radio, "25%", ID_VOL_25, p > 12 && p <= 37, avail, {}});
    vol_menu.children.push_back({MenuItem::Radio, "0%", ID_VOL_0, p <= 12, avail, {}});
    items.push_back(std::move(vol_menu));
    items.push_back({MenuItem::Separator, {}, 0, false, true, {}});
    auto devices = audio_->devices();
    if (devices.empty()) {
        items.push_back({MenuItem::Command, "No microphones found", 0, false, false, {}});
    } else {
        MenuItem group{MenuItem::Submenu, "Microphone", 0, false, true, {}};
        for (size_t i = 0; i < devices.size(); ++i) {
            group.children.push_back({MenuItem::Radio, devices[i].name, ID_DEVICE_BASE + static_cast<int>(i),
                                      devices[i].is_default, true, {}});
        }
        items.push_back(std::move(group));
    }
    items.push_back({MenuItem::Separator, {}, 0, false, true, {}});
    items.push_back({MenuItem::Command, "Sound settings", ID_SETTINGS, false, true, {}});
    items.push_back({MenuItem::Check, "Start with system", ID_AUTOSTART, autostart_enabled(), true, {}});
    items.push_back({MenuItem::Separator, {}, 0, false, true, {}});
    items.push_back({MenuItem::Command, "Exit", ID_EXIT, false, true, {}});
    tray_->set_menu(items);
}

void App::toggle_mute() {
    if (!audio_->available()) return;
    audio_->set_muted(!audio_->muted());
    refresh_icon();
    rebuild_menu();
}

void App::adjust_volume(int wheel_delta) {
    if (!audio_->available()) return;
    float v = audio_->volume() + (static_cast<float>(wheel_delta) / 120.f) * 0.02f;
    if (!std::isfinite(v)) return;
    v = std::clamp(v, 0.f, 1.f);
    if (wheel_delta > 0 && audio_->muted()) audio_->set_muted(false);
    if (v <= 0.f) audio_->set_muted(true);
    audio_->set_volume(v);
    store_volume();
    if (audio_->muted()) tray_->show_osd("Mute");
    else tray_->show_osd(std::to_string(pct(v)) + "%");
    refresh_icon();
}

void App::on_menu(int id) {
    if (id == ID_MUTE) {
        toggle_mute();
        return;
    }
    if (id == ID_EXIT) {
        tray_->quit();
        return;
    }
    if (id == ID_SETTINGS) {
        open_sound_settings();
        return;
    }
    if (id == ID_AUTOSTART) {
        set_autostart(!autostart_enabled());
        rebuild_menu();
        return;
    }
    if (id >= ID_VOL_0 && id <= ID_VOL_100) {
        const float v = static_cast<float>(id - ID_VOL_0) * 0.25f;
        audio_->set_volume(v);
        audio_->set_muted(v <= 0.f);
        store_volume();
        refresh_icon();
        rebuild_menu();
        return;
    }
    if (id >= ID_DEVICE_BASE) {
        auto devices = audio_->devices();
        const size_t i = static_cast<size_t>(id - ID_DEVICE_BASE);
        if (i < devices.size()) {
            preferred_ = devices[i].id;
            failover_.clear();
            audio_->set_default_device(devices[i].id);
        }
        refresh_icon();
        rebuild_menu();
    }
}

void App::store_volume() {
    const std::string id = default_id(*audio_);
    if (!id.empty() && audio_->available()) volumes_[id] = audio_->volume();
}

void App::handle_failover() {
    const auto devices = audio_->devices();
    const std::string cur = default_id(*audio_);
    if (!cur.empty() && audio_->available()) volumes_[cur] = audio_->volume();
    if (preferred_.empty()) {
        preferred_ = cur;
        return;
    }
    if (!find_dev(devices, preferred_)) {
        std::string fb = find_dev(devices, cur) ? cur : std::string{};
        if (fb.empty()) {
            for (const auto& d : devices) {
                fb = d.id;
                break;
            }
        }
        if (fb.empty()) {
            failover_.clear();
            return;
        }
        if (failover_ != fb) {
            failover_ = fb;
            if (cur != fb) {
                audio_->set_default_device(fb);
                auto it = volumes_.find(fb);
                if (it != volumes_.end()) audio_->set_volume(it->second);
            }
            tray_->show_osd(osd_name(devices, fb));
        }
        return;
    }
    if (failover_.empty()) {
        if (!cur.empty() && cur != preferred_) preferred_ = cur;
        return;
    }
    if (cur != preferred_) {
        audio_->set_default_device(preferred_);
        auto it = volumes_.find(preferred_);
        if (it != volumes_.end()) audio_->set_volume(it->second);
        tray_->show_osd(osd_name(devices, preferred_));
    }
    failover_.clear();
}
