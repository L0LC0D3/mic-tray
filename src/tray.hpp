#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

struct MenuItem {
    enum Type { Command, Check, Radio, Separator, Submenu };
    Type type = Command;
    std::string label;
    int id = 0;
    bool checked = false;
    bool enabled = true;
    std::vector<MenuItem> children;
};

class Tray {
public:
    virtual ~Tray() = default;
    virtual void set_tooltip(const std::string& text) = 0;
    virtual void set_icon(bool muted, float volume, bool available) = 0;
    virtual void set_menu(const std::vector<MenuItem>& items) = 0;
    virtual void set_on_menu(std::function<void(int id)> cb) = 0;
    virtual void set_on_menu_open(std::function<void()> cb) = 0;
    virtual void set_on_click(std::function<void()> cb) = 0;
    virtual void set_on_scroll(std::function<void(int delta)> cb) = 0;
    virtual void show_osd(const std::string& text) = 0;
    virtual void invoke(std::function<void()> fn) = 0;
    virtual void quit() = 0;
    virtual int run_loop() = 0;
};

std::unique_ptr<Tray> create_tray();
