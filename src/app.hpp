#pragma once

#include "audio.hpp"
#include "tray.hpp"

#include <memory>

class App {
public:
    int run();

private:
    void refresh_icon();
    void rebuild_menu();
    void toggle_mute();
    void adjust_volume(int wheel_delta);
    void on_menu(int id);

    std::unique_ptr<Audio> audio_;
    std::unique_ptr<Tray> tray_;
};
