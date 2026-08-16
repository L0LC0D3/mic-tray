#pragma once

#include "audio.hpp"
#include "tray.hpp"

#include <memory>
#include <string>
#include <unordered_map>

class App {
public:
    int run();

private:
    void refresh_icon();
    void rebuild_menu();
    void toggle_mute();
    void adjust_volume(int wheel_delta);
    void on_menu(int id);
    void store_volume();
    void handle_failover();

    std::unique_ptr<Audio> audio_;
    std::unique_ptr<Tray> tray_;
    std::string preferred_;
    std::string failover_;
    std::unordered_map<std::string, float> volumes_;
};
