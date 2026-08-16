#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

struct MicDevice {
    std::string id;
    std::string name;
    bool is_default = false;
};

class Audio {
public:
    virtual ~Audio() = default;
    virtual std::vector<MicDevice> devices() = 0;
    virtual bool available() = 0;
    virtual bool muted() = 0;
    virtual float volume() = 0;
    virtual void set_muted(bool muted) = 0;
    virtual void set_volume(float v) = 0;
    virtual void set_default_device(const std::string& id) = 0;
    virtual float peak() = 0;
    virtual void set_on_change(std::function<void()> cb) = 0;
    virtual void set_on_level(std::function<void()> cb) = 0;
};

std::unique_ptr<Audio> create_audio();
