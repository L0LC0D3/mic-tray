#include "audio.hpp"
#include "icon.hpp"
#include "platform.hpp"
#include "tray.hpp"

#include <gdk-pixbuf/gdk-pixbuf.h>
#include <gio/gio.h>
#include <gtk/gtk.h>
#include <pulse/pulseaudio.h>

#ifdef HAVE_APPINDICATOR
#if defined(__has_include) && __has_include(<libayatana-appindicator/app-indicator.h>)
#include <libayatana-appindicator/app-indicator.h>
#else
#include <libappindicator/app-indicator.h>
#endif
#endif

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

GdkPixbuf* make_pixbuf(int sz, bool muted, float level, bool available) {
    std::size_t png_n = 0;
    const unsigned char* png = mic_icon_png(muted || !available, &png_n);
    GInputStream* stream = g_memory_input_stream_new_from_data(png, static_cast<gssize>(png_n), nullptr);
    GdkPixbuf* pb = gdk_pixbuf_new_from_stream_at_scale(stream, sz, sz, TRUE, nullptr, nullptr);
    g_object_unref(stream);
    if (pb && !muted && available && level > 0.f && gdk_pixbuf_get_n_channels(pb) == 4 && gdk_pixbuf_get_has_alpha(pb)) {
        mic_icon_apply_level(gdk_pixbuf_get_pixels(pb), gdk_pixbuf_get_width(pb), gdk_pixbuf_get_height(pb),
                             gdk_pixbuf_get_rowstride(pb), false, level);
    }
    return pb;
}

int icon_level(float v) {
    if (!std::isfinite(v) || v < 0.04f) return 0;
    return std::clamp(static_cast<int>(v * 8.f + 0.5f), 0, 8);
}

class LinAudio final : public Audio {
public:
    LinAudio() {
        ml_ = pa_threaded_mainloop_new();
        if (!ml_) return;
        ctx_ = pa_context_new(pa_threaded_mainloop_get_api(ml_), "mic-tray");
        if (!ctx_) return;
        pa_context_set_state_callback(ctx_, &LinAudio::state_cb, this);
        pa_threaded_mainloop_lock(ml_);
        if (pa_threaded_mainloop_start(ml_) < 0) {
            pa_threaded_mainloop_unlock(ml_);
            return;
        }
        started_ = true;
        if (pa_context_connect(ctx_, nullptr, PA_CONTEXT_NOFLAGS, nullptr) >= 0) {
            for (int i = 0; i < 400; ++i) {
                const pa_context_state_t st = pa_context_get_state(ctx_);
                if (st == PA_CONTEXT_READY) {
                    ready_ = true;
                    break;
                }
                if (!PA_CONTEXT_IS_GOOD(st)) break;
                pa_threaded_mainloop_wait(ml_);
            }
        }
        if (ready_) {
            pa_context_set_subscribe_callback(ctx_, &LinAudio::sub_cb, this);
            pa_operation* sub = pa_context_subscribe(
                ctx_,
                static_cast<pa_subscription_mask_t>(PA_SUBSCRIPTION_MASK_SOURCE | PA_SUBSCRIPTION_MASK_SOURCE_OUTPUT |
                                                    PA_SUBSCRIPTION_MASK_SERVER),
                nullptr, nullptr);
            if (sub) pa_operation_unref(sub);
            refresh_locked();
        }
        pa_threaded_mainloop_unlock(ml_);
    }

    ~LinAudio() override {
        on_level_ = nullptr;
        on_change_ = nullptr;
        if (!ml_) return;
        if (started_) {
            pa_threaded_mainloop_lock(ml_);
            destroy_meter();
            if (ctx_) {
                pa_context_disconnect(ctx_);
                pa_context_unref(ctx_);
                ctx_ = nullptr;
            }
            pa_threaded_mainloop_unlock(ml_);
            pa_threaded_mainloop_stop(ml_);
        } else if (ctx_) {
            pa_context_unref(ctx_);
            ctx_ = nullptr;
        }
        pa_threaded_mainloop_free(ml_);
    }

    std::vector<MicDevice> devices() override {
        std::lock_guard<std::mutex> lock(mu_);
        return devices_;
    }

    bool available() override {
        std::lock_guard<std::mutex> lock(mu_);
        return ready_ && !default_source_.empty();
    }

    bool muted() override {
        std::lock_guard<std::mutex> lock(mu_);
        return muted_;
    }

    float volume() override {
        std::lock_guard<std::mutex> lock(mu_);
        return volume_;
    }

    void set_muted(bool muted) override {
        std::string name;
        {
            std::lock_guard<std::mutex> lock(mu_);
            muted_ = muted;
            name = default_source_;
        }
        if (!ctx_) return;
        pa_threaded_mainloop_lock(ml_);
        if (!name.empty()) {
            pa_operation* op = pa_context_set_source_mute_by_name(ctx_, name.c_str(), muted ? 1 : 0, nullptr, nullptr);
            if (op) pa_operation_unref(op);
        }
        ensure_meter();
        pa_threaded_mainloop_unlock(ml_);
    }

    void set_volume(float v) override {
        v = std::clamp(v, 0.f, 1.f);
        int channels = 1;
        std::string name;
        {
            std::lock_guard<std::mutex> lock(mu_);
            volume_ = v;
            channels = std::max(1, channels_);
            name = default_source_;
        }
        if (!ctx_ || name.empty()) return;
        pa_cvolume cv{};
        unsigned ch = static_cast<unsigned>(std::clamp(channels, 1, static_cast<int>(PA_CHANNELS_MAX)));
        pa_cvolume_set(&cv, ch, pa_sw_volume_from_linear(v));
        pa_threaded_mainloop_lock(ml_);
        pa_operation* op = pa_context_set_source_volume_by_name(ctx_, name.c_str(), &cv, nullptr, nullptr);
        if (op) pa_operation_unref(op);
        pa_threaded_mainloop_unlock(ml_);
    }

    void set_default_device(const std::string& id) override {
        if (!ctx_ || id.empty()) return;
        pa_threaded_mainloop_lock(ml_);
        pa_operation* op = pa_context_set_default_source(ctx_, id.c_str(), &LinAudio::success_cb, this);
        wait_op(op);
        refresh_locked();
        uint32_t src_idx = PA_INVALID_INDEX;
        {
            std::lock_guard<std::mutex> lock(mu_);
            auto it = source_index_.find(id);
            if (it != source_index_.end()) src_idx = it->second;
        }
        if (src_idx != PA_INVALID_INDEX) {
            move_idx_ = src_idx;
            pa_operation* list = pa_context_get_source_output_info_list(ctx_, &LinAudio::move_cb, this);
            wait_op(list);
        }
        pa_threaded_mainloop_unlock(ml_);
    }

    void set_on_change(std::function<void()> cb) override {
        std::lock_guard<std::mutex> lock(mu_);
        on_change_ = std::move(cb);
    }

    float peak() override { return peak_.load(); }

    void set_on_level(std::function<void()> cb) override {
        std::lock_guard<std::mutex> lock(mu_);
        on_level_ = std::move(cb);
    }

private:
    void wait_op(pa_operation* op) {
        if (!op) return;
        while (pa_operation_get_state(op) == PA_OPERATION_RUNNING) {
            if (!ctx_ || !PA_CONTEXT_IS_GOOD(pa_context_get_state(ctx_))) break;
            pa_threaded_mainloop_wait(ml_);
        }
        pa_operation_unref(op);
    }

    void refresh_locked() {
        pa_operation* op = pa_context_get_server_info(ctx_, &LinAudio::server_cb, this);
        wait_op(op);
        pending_.clear();
        pending_index_.clear();
        op = pa_context_get_source_info_list(ctx_, &LinAudio::source_cb, this);
        wait_op(op);
        {
            std::lock_guard<std::mutex> lock(mu_);
            devices_ = pending_;
            source_index_ = pending_index_;
        }
        ensure_meter();
    }

    void destroy_meter() {
        if (!meter_) return;
        pa_stream_disconnect(meter_);
        pa_stream_unref(meter_);
        meter_ = nullptr;
        meter_src_.clear();
        env_ = 0.f;
        peak_.store(0.f);
    }

    void ensure_meter() {
        std::string src;
        bool mute = false;
        {
            std::lock_guard<std::mutex> lock(mu_);
            src = default_source_;
            mute = muted_;
        }
        if (!ready_ || src.empty() || mute) {
            const bool had = meter_ || qlevel_ != 0;
            destroy_meter();
            qlevel_ = 0;
            if (had) notify_level();
            return;
        }
        if (meter_ && meter_src_ == src) return;
        destroy_meter();
        pa_sample_spec ss{};
        ss.format = PA_SAMPLE_FLOAT32NE;
        ss.rate = 44100;
        ss.channels = 1;
        meter_ = pa_stream_new(ctx_, "mic-tray-meter", &ss, nullptr);
        if (!meter_) return;
        meter_src_ = src;
        pa_stream_set_read_callback(meter_, &LinAudio::meter_read, this);
        pa_buffer_attr attr{};
        attr.maxlength = static_cast<uint32_t>(-1);
        attr.tlength = static_cast<uint32_t>(-1);
        attr.prebuf = static_cast<uint32_t>(-1);
        attr.minreq = static_cast<uint32_t>(-1);
        attr.fragsize = 1764;
        pa_stream_connect_record(
            meter_, src.c_str(), &attr,
            static_cast<pa_stream_flags_t>(PA_STREAM_ADJUST_LATENCY | PA_STREAM_DONT_INHIBIT_AUTO_SUSPEND));
    }

    void notify_level() {
        bool expected = false;
        if (!idle_level_queued_.compare_exchange_strong(expected, true)) return;
        g_idle_add(
            [](gpointer p) -> gboolean {
                auto* self = static_cast<LinAudio*>(p);
                std::function<void()> cb;
                {
                    std::lock_guard<std::mutex> lock(self->mu_);
                    cb = self->on_level_;
                    self->idle_level_queued_ = false;
                }
                if (cb) cb();
                return G_SOURCE_REMOVE;
            },
            this);
    }

    void notify() {
        bool expected = false;
        if (!idle_queued_.compare_exchange_strong(expected, true)) return;
        g_idle_add(
            [](gpointer p) -> gboolean {
                auto* self = static_cast<LinAudio*>(p);
                std::function<void()> cb;
                {
                    std::lock_guard<std::mutex> lock(self->mu_);
                    cb = self->on_change_;
                    self->idle_queued_ = false;
                }
                if (cb) cb();
                return G_SOURCE_REMOVE;
            },
            this);
    }

    static void state_cb(pa_context* ctx, void* userdata) {
        auto* self = static_cast<LinAudio*>(userdata);
        const pa_context_state_t st = pa_context_get_state(ctx);
        if (st == PA_CONTEXT_READY || st == PA_CONTEXT_FAILED || st == PA_CONTEXT_TERMINATED) {
            pa_threaded_mainloop_signal(self->ml_, 0);
        }
    }

    static void success_cb(pa_context*, int, void* userdata) {
        pa_threaded_mainloop_signal(static_cast<LinAudio*>(userdata)->ml_, 0);
    }

    static void sub_cb(pa_context* ctx, pa_subscription_event_type_t, uint32_t, void* userdata) {
        auto* self = static_cast<LinAudio*>(userdata);
        if (!ctx || !PA_CONTEXT_IS_GOOD(pa_context_get_state(ctx))) return;
        self->refresh_locked();
        self->notify();
    }

    static void server_cb(pa_context*, const pa_server_info* info, void* userdata) {
        auto* self = static_cast<LinAudio*>(userdata);
        if (info && info->default_source_name) {
            std::lock_guard<std::mutex> lock(self->mu_);
            self->default_source_ = info->default_source_name;
        }
        pa_threaded_mainloop_signal(self->ml_, 0);
    }

    static void source_cb(pa_context*, const pa_source_info* info, int eol, void* userdata) {
        auto* self = static_cast<LinAudio*>(userdata);
        if (eol) {
            pa_threaded_mainloop_signal(self->ml_, 0);
            return;
        }
        if (!info || info->monitor_of_sink != PA_INVALID_INDEX) return;
        MicDevice d;
        d.id = info->name ? info->name : "";
        d.name = info->description ? info->description : d.id;
        std::lock_guard<std::mutex> lock(self->mu_);
        d.is_default = (d.id == self->default_source_);
        if (d.is_default) {
            self->muted_ = info->mute != 0;
            self->volume_ = static_cast<float>(pa_sw_volume_to_linear(pa_cvolume_avg(&info->volume)));
            self->channels_ = std::clamp(static_cast<int>(info->volume.channels), 1, static_cast<int>(PA_CHANNELS_MAX));
        }
        self->pending_index_[d.id] = info->index;
        self->pending_.push_back(std::move(d));
    }

    static void move_cb(pa_context* ctx, const pa_source_output_info* info, int eol, void* userdata) {
        auto* self = static_cast<LinAudio*>(userdata);
        if (eol) {
            pa_threaded_mainloop_signal(self->ml_, 0);
            return;
        }
        if (!info) return;
        pa_operation* op = pa_context_move_source_output_by_index(ctx, info->index, self->move_idx_, nullptr, nullptr);
        if (op) pa_operation_unref(op);
    }

    static void meter_read(pa_stream* s, size_t, void* userdata) {
        auto* self = static_cast<LinAudio*>(userdata);
        const void* data = nullptr;
        size_t sz = 0;
        if (pa_stream_peek(s, &data, &sz) < 0) return;
        float instant = 0.f;
        if (data && sz >= sizeof(float)) {
            const auto* f = static_cast<const float*>(data);
            const int n = static_cast<int>(sz / sizeof(float));
            double acc = 0;
            for (int i = 0; i < n; ++i) acc += static_cast<double>(f[i]) * f[i];
            instant = std::clamp(static_cast<float>(std::sqrt(acc / n)) * 6.f, 0.f, 1.f);
        }
        if (sz) pa_stream_drop(s);
        float env = self->env_;
        if (instant > env) env = instant;
        else env *= 0.78f;
        if (env < 0.04f) env = 0.f;
        self->env_ = env;
        self->peak_.store(env);
        const int q = icon_level(env);
        if (q == self->qlevel_) return;
        self->qlevel_ = q;
        self->notify_level();
    }

    pa_threaded_mainloop* ml_ = nullptr;
    pa_context* ctx_ = nullptr;
    bool ready_ = false;
    bool started_ = false;
    std::mutex mu_;
    std::vector<MicDevice> devices_;
    std::vector<MicDevice> pending_;
    std::unordered_map<std::string, uint32_t> source_index_;
    std::unordered_map<std::string, uint32_t> pending_index_;
    std::string default_source_;
    bool muted_ = false;
    float volume_ = 1.f;
    int channels_ = 1;
    uint32_t move_idx_ = PA_INVALID_INDEX;
    std::function<void()> on_change_;
    std::function<void()> on_level_;
    std::atomic<bool> idle_queued_{false};
    std::atomic<bool> idle_level_queued_{false};
    std::atomic<float> peak_{0.f};
    pa_stream* meter_ = nullptr;
    std::string meter_src_;
    float env_ = 0.f;
    int qlevel_ = 0;
};

class LinTray final : public Tray {
public:
    LinTray() {
#ifdef HAVE_APPINDICATOR
        indicator_ = app_indicator_new("mic-tray", "audio-input-microphone", APP_INDICATOR_CATEGORY_APPLICATION_STATUS);
        app_indicator_set_status(indicator_, APP_INDICATOR_STATUS_ACTIVE);
        g_signal_connect(indicator_, "scroll-event", G_CALLBACK(on_ai_scroll), this);
#else
        status_ = gtk_status_icon_new();
        gtk_status_icon_set_visible(status_, TRUE);
        gtk_status_icon_set_title(status_, "Mic Tray");
        g_signal_connect(status_, "activate", G_CALLBACK(on_activate), this);
        g_signal_connect(status_, "popup-menu", G_CALLBACK(on_popup), this);
        g_signal_connect(status_, "scroll-event", G_CALLBACK(on_scroll_ev), this);
#endif
        set_icon(false, 1.f, true);
    }

    void set_tooltip(const std::string& text) override {
        tip_ = text;
        if (osd_visible_) return;
#ifdef HAVE_APPINDICATOR
        app_indicator_set_title(indicator_, text.c_str());
#else
        gtk_status_icon_set_tooltip_text(status_, text.c_str());
#endif
    }

    void set_icon(bool muted, float volume, bool available) override {
        const bool off = muted || !available;
        const int lv = off ? 0 : icon_level(volume);
        if (icon_ready_ && off == last_off_ && lv == last_lv_) return;
        GdkPixbuf* pb = make_pixbuf(32, muted, volume, available);
        if (!pb) return;
#ifdef HAVE_APPINDICATOR
        const char* cache = g_get_user_cache_dir();
        std::string dir = std::string(cache ? cache : "/tmp") + "/mic-tray";
        g_mkdir_with_parents(dir.c_str(), 0755);
        icon_flip_ = !icon_flip_;
        const std::string path = dir + (icon_flip_ ? "/icon-a.png" : "/icon-b.png");
        gdk_pixbuf_save(pb, path.c_str(), "png", nullptr, nullptr);
        app_indicator_set_icon_full(indicator_, path.c_str(), "microphone");
#else
        gtk_status_icon_set_from_pixbuf(status_, pb);
#endif
        g_object_unref(pb);
        last_off_ = off;
        last_lv_ = lv;
        icon_ready_ = true;
    }

    void set_menu(const std::vector<MenuItem>& items) override {
        items_ = items;
        ignore_activate_ = true;
        if (!menu_) {
            menu_ = gtk_menu_new();
            g_object_ref_sink(menu_);
        } else {
            GList* children = gtk_container_get_children(GTK_CONTAINER(menu_));
            for (GList* l = children; l; l = l->next) gtk_widget_destroy(GTK_WIDGET(l->data));
            g_list_free(children);
        }
        mute_item_ = nullptr;
        fill_menu(GTK_MENU(menu_), items);
        gtk_widget_show_all(menu_);
#ifdef HAVE_APPINDICATOR
        app_indicator_set_menu(indicator_, GTK_MENU(menu_));
        if (mute_item_) app_indicator_set_secondary_activate_target(indicator_, mute_item_);
#endif
        ignore_activate_ = false;
    }

    void set_on_menu(std::function<void(int id)> cb) override { on_menu_ = std::move(cb); }
    void set_on_menu_open(std::function<void()> cb) override { on_menu_open_ = std::move(cb); }
    void set_on_click(std::function<void()> cb) override { on_click_ = std::move(cb); }
    void set_on_scroll(std::function<void(int delta)> cb) override { on_scroll_ = std::move(cb); }

    void show_osd(const std::string& text) override {
        osd_visible_ = true;
#ifndef HAVE_APPINDICATOR
        gtk_status_icon_set_tooltip_text(status_, "");
#endif
        if (!osd_window_) {
            osd_window_ = gtk_window_new(GTK_WINDOW_POPUP);
            gtk_window_set_type_hint(GTK_WINDOW(osd_window_), GDK_WINDOW_TYPE_HINT_NOTIFICATION);
            gtk_window_set_keep_above(GTK_WINDOW(osd_window_), TRUE);
            gtk_window_set_decorated(GTK_WINDOW(osd_window_), FALSE);
            gtk_window_set_skip_taskbar_hint(GTK_WINDOW(osd_window_), TRUE);
            gtk_window_set_accept_focus(GTK_WINDOW(osd_window_), FALSE);
            gtk_widget_set_size_request(osd_window_, 148, 52);
            osd_label_ = gtk_label_new("");
            PangoAttrList* attrs = pango_attr_list_new();
            pango_attr_list_insert(attrs, pango_attr_size_new(18 * PANGO_SCALE));
            pango_attr_list_insert(attrs, pango_attr_weight_new(PANGO_WEIGHT_SEMIBOLD));
            gtk_label_set_attributes(GTK_LABEL(osd_label_), attrs);
            pango_attr_list_unref(attrs);
            gtk_container_add(GTK_CONTAINER(osd_window_), osd_label_);
        }
        gtk_label_set_text(GTK_LABEL(osd_label_), text.c_str());
        GdkRectangle geo{0, 0, 800, 600};
        GdkDisplay* d = gdk_display_get_default();
        if (d) {
#if GTK_CHECK_VERSION(3, 22, 0)
            GdkSeat* seat = gdk_display_get_default_seat(d);
            GdkDevice* pointer = seat ? gdk_seat_get_pointer(seat) : nullptr;
            int px = 0, py = 0;
            if (pointer) gdk_device_get_position(pointer, nullptr, &px, &py);
            GdkMonitor* m = gdk_display_get_monitor_at_point(d, px, py);
            if (!m) m = gdk_display_get_primary_monitor(d);
            if (m) gdk_monitor_get_workarea(m, &geo);
#else
            GdkScreen* sc = gdk_display_get_default_screen(d);
            if (sc) {
                const int n = gdk_screen_get_primary_monitor(sc);
                gdk_screen_get_monitor_workarea(sc, n, &geo);
            }
#endif
        }
        gtk_window_move(GTK_WINDOW(osd_window_), geo.x + geo.width - 168, geo.y + geo.height - 72);
        gtk_widget_show_all(osd_window_);
        if (osd_timeout_) g_source_remove(osd_timeout_);
        osd_timeout_ = g_timeout_add(900, &LinTray::hide_osd, this);
    }

    void invoke(std::function<void()> fn) override {
        auto* heap = new std::function<void()>(std::move(fn));
        g_idle_add(
            [](gpointer p) -> gboolean {
                auto* f = static_cast<std::function<void()>*>(p);
                (*f)();
                delete f;
                return G_SOURCE_REMOVE;
            },
            heap);
    }

    void quit() override { gtk_main_quit(); }
    int run_loop() override {
        gtk_main();
        return 0;
    }

private:
    void fill_menu(GtkMenu* menu, const std::vector<MenuItem>& items) {
        GSList* radio = nullptr;
        for (const auto& it : items) {
            GtkWidget* w = nullptr;
            if (it.type == MenuItem::Separator) {
                w = gtk_separator_menu_item_new();
            } else if (it.type == MenuItem::Submenu) {
                w = gtk_menu_item_new_with_label(it.label.c_str());
                GtkWidget* sub = gtk_menu_new();
                fill_menu(GTK_MENU(sub), it.children);
                gtk_menu_item_set_submenu(GTK_MENU_ITEM(w), sub);
            } else if (it.type == MenuItem::Check) {
                w = gtk_check_menu_item_new_with_label(it.label.c_str());
                gtk_check_menu_item_set_active(GTK_CHECK_MENU_ITEM(w), it.checked);
            } else if (it.type == MenuItem::Radio) {
                w = gtk_radio_menu_item_new_with_label(radio, it.label.c_str());
                radio = gtk_radio_menu_item_get_group(GTK_RADIO_MENU_ITEM(w));
                gtk_check_menu_item_set_active(GTK_CHECK_MENU_ITEM(w), it.checked);
            } else {
                w = gtk_menu_item_new_with_label(it.label.c_str());
            }
            gtk_widget_set_sensitive(w, it.enabled);
            if (it.id && it.type != MenuItem::Submenu && it.type != MenuItem::Separator) {
                g_object_set_data(G_OBJECT(w), "mid", GINT_TO_POINTER(it.id));
                g_signal_connect(w, "activate", G_CALLBACK(on_item), this);
                if (it.id == 1) mute_item_ = w;
            }
            gtk_menu_shell_append(GTK_MENU_SHELL(menu), w);
        }
    }

    static void on_item(GtkMenuItem* item, gpointer p) {
        auto* t = static_cast<LinTray*>(p);
        if (t->ignore_activate_ || !t->on_menu_) return;
        const int id = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(item), "mid"));
        if (id) t->on_menu_(id);
    }

#ifndef HAVE_APPINDICATOR
    static void on_activate(GtkStatusIcon*, gpointer p) {
        auto* t = static_cast<LinTray*>(p);
        if (t->on_click_) t->on_click_();
    }

    static void on_popup(GtkStatusIcon* icon, guint button, guint32 time, gpointer p) {
        auto* t = static_cast<LinTray*>(p);
        if (t->on_menu_open_) t->on_menu_open_();
        if (!t->menu_) return;
#if GTK_CHECK_VERSION(3, 22, 0)
        (void)icon;
        (void)button;
        (void)time;
        gtk_menu_popup_at_pointer(GTK_MENU(t->menu_), nullptr);
#else
        gtk_menu_popup(GTK_MENU(t->menu_), nullptr, nullptr, gtk_status_icon_position_menu, icon, button, time);
#endif
    }

    static gboolean on_scroll_ev(GtkStatusIcon*, GdkEventScroll* e, gpointer p) {
        auto* t = static_cast<LinTray*>(p);
        int d = 0;
        if (e->direction == GDK_SCROLL_UP) d = 120;
        else if (e->direction == GDK_SCROLL_DOWN) d = -120;
        else if (e->direction == GDK_SCROLL_SMOOTH) d = static_cast<int>(-e->delta_y * 120.0);
        if (d && t->on_scroll_) t->on_scroll_(d);
        return TRUE;
    }
#endif

#ifdef HAVE_APPINDICATOR
    static void on_ai_scroll(AppIndicator*, gint delta, GdkScrollDirection dir, gpointer p) {
        auto* t = static_cast<LinTray*>(p);
        int d = delta != 0 ? delta : 1;
        if (dir == GDK_SCROLL_DOWN || dir == GDK_SCROLL_LEFT) d = -d;
        if (t->on_scroll_) t->on_scroll_(d * 120);
    }
#endif

    static gboolean hide_osd(gpointer p) {
        auto* t = static_cast<LinTray*>(p);
        if (t->osd_window_) gtk_widget_hide(t->osd_window_);
        t->osd_timeout_ = 0;
        t->osd_visible_ = false;
#ifndef HAVE_APPINDICATOR
        if (!t->tip_.empty()) gtk_status_icon_set_tooltip_text(t->status_, t->tip_.c_str());
#endif
        return G_SOURCE_REMOVE;
    }

#ifdef HAVE_APPINDICATOR
    AppIndicator* indicator_ = nullptr;
    bool icon_flip_ = false;
#else
    GtkStatusIcon* status_ = nullptr;
#endif
    GtkWidget* menu_ = nullptr;
    GtkWidget* mute_item_ = nullptr;
    GtkWidget* osd_window_ = nullptr;
    GtkWidget* osd_label_ = nullptr;
    guint osd_timeout_ = 0;
    bool ignore_activate_ = false;
    bool last_off_ = false;
    int last_lv_ = -1;
    bool icon_ready_ = false;
    bool osd_visible_ = false;
    std::string tip_;
    std::vector<MenuItem> items_;
    std::function<void(int)> on_menu_;
    std::function<void()> on_menu_open_;
    std::function<void()> on_click_;
    std::function<void(int)> on_scroll_;
};

int g_lockfd = -1;

std::string exe_path() {
    char buf[4096];
    const ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n < 0) return "mic-tray";
    buf[n] = 0;
    return buf;
}

std::string autostart_path() {
    const char* cfg = g_get_user_config_dir();
    return std::string(cfg && *cfg ? cfg : ".") + "/autostart/mic-tray.desktop";
}

} // namespace

bool platform_init() { return gtk_init_check(nullptr, nullptr) != FALSE; }

bool acquire_single_instance() {
    const char* run = g_get_user_runtime_dir();
    const std::string path = std::string(run && *run ? run : "/tmp") + "/mic-tray.lock";
    g_lockfd = open(path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0644);
    if (g_lockfd < 0) return true;
    return flock(g_lockfd, LOCK_EX | LOCK_NB) == 0;
}

void open_sound_settings() {
    const char* cmds[] = {"pavucontrol", "pavucontrol-qt", "kmix", "xfce4-mixer", "gnome-control-center",
                          "unity-control-center", "cinnamon-settings", "kcmshell6", "kcmshell5"};
    const char* args[] = {nullptr, nullptr, nullptr, nullptr, "sound", "sound", "sound", "kcm_pulseaudio",
                          "kcm_pulseaudio"};
    for (size_t i = 0; i < sizeof(cmds) / sizeof(cmds[0]); ++i) {
        gchar* found = g_find_program_in_path(cmds[i]);
        if (!found) continue;
        if (args[i]) {
            gchar* quoted = g_shell_quote(found);
            std::string line = std::string(quoted) + " " + args[i];
            g_free(quoted);
            g_spawn_command_line_async(line.c_str(), nullptr);
        } else {
            g_spawn_command_line_async(found, nullptr);
        }
        g_free(found);
        return;
    }
}

bool autostart_enabled() { return g_file_test(autostart_path().c_str(), G_FILE_TEST_EXISTS); }

void set_autostart(bool on) {
    const std::string path = autostart_path();
    if (!on) {
        unlink(path.c_str());
        return;
    }
    const std::string dir = std::string(g_get_user_config_dir()) + "/autostart";
    g_mkdir_with_parents(dir.c_str(), 0755);
    const std::string body = std::string("[Desktop Entry]\nType=Application\nName=Mic Tray\nExec=\"") + exe_path() +
                             "\"\nX-GNOME-Autostart-enabled=true\n";
    g_file_set_contents(path.c_str(), body.c_str(), -1, nullptr);
}

std::unique_ptr<Audio> create_audio() { return std::make_unique<LinAudio>(); }
std::unique_ptr<Tray> create_tray() { return std::make_unique<LinTray>(); }
