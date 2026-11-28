// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors

/* UNIX domain socket navigation and testing protocol (docs/notes/navigation_harness.md).
 *
 * Header-only implementation providing lockstep frame control, engine state
 * telemetry, relative input injection, and interactive recording over W2048_NAV_SOCK.
 */
#ifndef PORT_NAV_PROTOCOL_H
#define PORT_NAV_PROTOCOL_H

#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <fcntl.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>
#include <functional>
#include <algorithm>

namespace nav {

struct NavTouch {
    bool active = false;
    bool down = false;
    float x = 0.0f;
    float y = 0.0f;
};

struct NavInputState {
    uint32_t buttons = 0;
    uint8_t lx = 128;
    uint8_t ly = 128;
    uint8_t rx = 128;
    uint8_t ry = 128;
    NavTouch touch;
};

struct NavFrameTelem {
    uint32_t frame = 0;
    uint32_t vblanks = 0;
    uint64_t guest_us = 0;
    uint32_t draws = 0;
    bool scene_3d = false;
    uint32_t mode_id = 0;
    std::string mode_name;
    std::string track;
    std::string race_name;
    int reversed = 0;
    int race_active = 0;
    uint64_t pad_polls = 0;
    std::string screen;
    std::vector<std::string> fios_recent;
};

/* Lightweight JSON helpers to avoid heavyweight dependencies. */
inline std::string json_escape(const std::string &str) {
    std::string res;
    res.reserve(str.size() + 8);
    for (char c : str) {
        if (c == '"') res += "\\\"";
        else if (c == '\\') res += "\\\\";
        else if (c == '\n') res += "\\n";
        else if (c == '\r') res += "\\r";
        else if (c == '\t') res += "\\t";
        else if (static_cast<unsigned char>(c) >= 32 && static_cast<unsigned char>(c) < 127) res += c;
        else {
            char hex[8];
            std::snprintf(hex, sizeof(hex), "\\u%04x", static_cast<unsigned char>(c));
            res += hex;
        }
    }
    return res;
}

inline std::string get_json_str(const std::string &json, const std::string &key) {
    const std::string pattern = "\"" + key + "\"";
    size_t pos = json.find(pattern);
    if (pos == std::string::npos) return "";
    pos = json.find(':', pos + pattern.size());
    if (pos == std::string::npos) return "";
    pos = json.find_first_not_of(" \t\r\n", pos + 1);
    if (pos == std::string::npos || json[pos] != '"') return "";
    size_t end = json.find('"', pos + 1);
    if (end == std::string::npos) return "";
    return json.substr(pos + 1, end - pos - 1);
}

inline uint64_t get_json_uint64(const std::string &json, const std::string &key, uint64_t def_val = 0) {
    const std::string pattern = "\"" + key + "\"";
    size_t pos = json.find(pattern);
    if (pos == std::string::npos) return def_val;
    pos = json.find(':', pos + pattern.size());
    if (pos == std::string::npos) return def_val;
    pos = json.find_first_not_of(" \t\r\n", pos + 1);
    if (pos == std::string::npos) return def_val;
    if (json.compare(pos, 2, "0x") == 0 || json.compare(pos, 2, "0X") == 0) {
        return std::strtoull(json.c_str() + pos, nullptr, 16);
    }
    return std::strtoull(json.c_str() + pos, nullptr, 10);
}

inline uint32_t get_json_uint(const std::string &json, const std::string &key, uint32_t def_val = 0) {
    return static_cast<uint32_t>(get_json_uint64(json, key, def_val));
}

inline float get_json_float(const std::string &json, const std::string &key, float def_val = 0.0f) {
    const std::string pattern = "\"" + key + "\"";
    size_t pos = json.find(pattern);
    if (pos == std::string::npos) return def_val;
    pos = json.find(':', pos + pattern.size());
    if (pos == std::string::npos) return def_val;
    pos = json.find_first_not_of(" \t\r\n", pos + 1);
    if (pos == std::string::npos) return def_val;
    return std::strtof(json.c_str() + pos, nullptr);
}

inline bool get_json_bool(const std::string &json, const std::string &key, bool def_val = false) {
    const std::string pattern = "\"" + key + "\"";
    size_t pos = json.find(pattern);
    if (pos == std::string::npos) return def_val;
    pos = json.find(':', pos + pattern.size());
    if (pos == std::string::npos) return def_val;
    pos = json.find_first_not_of(" \t\r\n", pos + 1);
    if (pos == std::string::npos) return def_val;
    if (json.compare(pos, 4, "true") == 0) return true;
    if (json.compare(pos, 5, "false") == 0) return false;
    if (json[pos] == '1') return true;
    if (json[pos] == '0') return false;
    return def_val;
}

class NavController {
public:
    static NavController &instance() {
        static NavController inst;
        return inst;
    }

    bool is_active() const { return active_; }
    bool is_recording() const { return recording_mode_; }
    const NavInputState &input_state() const { return injected_input_; }
    NavInputState &input_state() { return injected_input_; }

    bool init() {
        const char *const sock_path = std::getenv("W2048_NAV_SOCK");
        if (sock_path == nullptr || sock_path[0] == '\0') {
            active_ = false;
            return false;
        }

        sock_fd_ = socket(AF_UNIX, SOCK_STREAM, 0);
        if (sock_fd_ < 0) {
            std::fprintf(stderr, "nav_protocol: failed to create socket\n");
            active_ = false;
            return false;
        }

        struct sockaddr_un addr;
        std::memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        std::strncpy(addr.sun_path, sock_path, sizeof(addr.sun_path) - 1);

        int attempts = 0;
        while (attempts < 10) {
            if (connect(sock_fd_, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) == 0) {
                break;
            }
            usleep(10000); // 10 ms retry
            attempts++;
        }

        if (attempts >= 10) {
            std::fprintf(stderr, "nav_protocol: failed to connect to %s\n", sock_path);
            close(sock_fd_);
            sock_fd_ = -1;
            active_ = false;
            return false;
        }

        active_ = true;
        std::fprintf(stderr, "nav_protocol: connected to %s\n", sock_path);
        return true;
    }

    void shutdown() {
        if (sock_fd_ >= 0) {
            close(sock_fd_);
            sock_fd_ = -1;
        }
        active_ = false;
    }

    bool write_msg(const std::string &msg) {
        if (!active_ || sock_fd_ < 0) return false;
        const char *ptr = msg.c_str();
        size_t remaining = msg.size();
        while (remaining > 0) {
            ssize_t n = write(sock_fd_, ptr, remaining);
            if (n <= 0) {
                std::fprintf(stderr, "nav_protocol: socket write failed\n");
                active_ = false;
                return false;
            }
            ptr += n;
            remaining -= static_cast<size_t>(n);
        }
        return true;
    }

    bool read_line(std::string &line) {
        line.clear();
        if (!active_ || sock_fd_ < 0) return false;
        while (true) {
            size_t nl = in_buf_.find('\n');
            if (nl != std::string::npos) {
                line = in_buf_.substr(0, nl);
                in_buf_.erase(0, nl + 1);
                return true;
            }
            char chunk[512];
            ssize_t n = read(sock_fd_, chunk, sizeof(chunk));
            if (n <= 0) {
                active_ = false;
                return false;
            }
            in_buf_.append(chunk, static_cast<size_t>(n));
        }
    }

    void send_telemetry(const NavFrameTelem &telem) {
        last_telem_frame_ = telem.frame;
        std::string json = "{\"event\":\"frame\",";
        json += "\"frame\":" + std::to_string(telem.frame) + ",";
        json += "\"vblanks\":" + std::to_string(telem.vblanks) + ",";
        json += "\"guest_us\":" + std::to_string(telem.guest_us) + ",";
        json += "\"draws\":" + std::to_string(telem.draws) + ",";
        json += "\"scene_3d\":" + std::string(telem.scene_3d ? "true" : "false") + ",";
        json += "\"mode_id\":" + std::to_string(telem.mode_id) + ",";
        json += "\"mode_name\":\"" + json_escape(telem.mode_name) + "\",";
        json += "\"track\":\"" + json_escape(telem.track) + "\",";
        json += "\"race_name\":\"" + json_escape(telem.race_name) + "\",";
        json += "\"reversed\":" + std::to_string(telem.reversed) + ",";
        json += "\"race_active\":" + std::to_string(telem.race_active) + ",";
        json += "\"pad_polls\":" + std::to_string(telem.pad_polls) + ",";
        json += "\"screen\":\"" + json_escape(telem.screen) + "\",";
        json += "\"fios_recent\":[";
        for (size_t i = 0; i < telem.fios_recent.size(); i++) {
            if (i > 0) json += ",";
            json += "\"" + json_escape(telem.fios_recent[i]) + "\"";
        }
        json += "]}\n";
        write_msg(json);
    }

    void record_input_event(const std::string &type, int code, float x, float y, bool down, uint32_t frame) {
        if (!active_ || !recording_mode_) return;
        uint32_t rel_frame = (frame >= last_recorded_frame_) ? (frame - last_recorded_frame_) : 0;
        last_recorded_frame_ = frame;
        std::string json = "{\"event\":\"recorded_input\",";
        json += "\"type\":\"" + type + "\",";
        json += "\"code\":" + std::to_string(code) + ",";
        json += "\"x\":" + std::to_string(x) + ",";
        json += "\"y\":" + std::to_string(y) + ",";
        json += "\"down\":" + std::string(down ? "true" : "false") + ",";
        json += "\"frame\":" + std::to_string(frame) + ",";
        json += "\"rel_frame\":" + std::to_string(rel_frame) + "}\n";
        write_msg(json);
    }

    /* `frame` is the presented-frame counter (the number the on-screen counter and frames.csv show, `tally.frames`);
     * `nav_frame` is the harness's frame base (the last telemetry frame, the one replay steps in) - they differ by the
     * present queue's lag, about two frames. The same pair is on pad events (`frame` = harness base, `pframe` = presented).
     * A marker the user pressed a key for: "jitter" (F9, does not halt anything), "checkpoint" (F8), "finish" (F10).
     * `host_ns` is CLOCK_MONOTONIC, the clock the frame log's host_ns column uses, so a mark can be placed in
     * frames.csv by time as well as by frame number. */
    void record_marker(const std::string &marker_type, uint32_t frame) {
        if (!active_ || !recording_mode_) return;
        uint32_t rel_frame = (frame >= last_recorded_frame_) ? (frame - last_recorded_frame_) : 0;
        last_recorded_frame_ = frame;
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        const unsigned long long host_ns = (unsigned long long)ts.tv_sec * 1000000000ull + (unsigned long long)ts.tv_nsec;
        std::string json = "{\"event\":\"recording_marker\",";
        json += "\"type\":\"" + marker_type + "\",";
        json += "\"frame\":" + std::to_string(frame) + ",";
        json += "\"nav_frame\":" + std::to_string(last_telem_frame_) + ",";
        json += "\"host_ns\":" + std::to_string(host_ns) + ",";
        json += "\"rel_frame\":" + std::to_string(rel_frame) + "}\n";
        write_msg(json);
    }

    /* The pad state the guest is reading (keyboard and gamepad merged, as `update_live_input` built it), reported
     * once per frame boundary but only when it changed: buttons differ, or an axis moved by more than
     * kPadDeadband from the last reported value, or an axis returned to exactly neutral. That bounds a 3-minute
     * race to a few thousand lines whatever a noisy stick does, and there is no cap on the count. */
    void record_pad_state(uint32_t frame, uint32_t pframe, uint32_t buttons, uint8_t lx, uint8_t ly, uint8_t rx, uint8_t ry) {
        if (!active_ || !recording_mode_) return;
        const uint8_t now[4] = {lx, ly, rx, ry};
        bool changed = buttons != pad_last_buttons_;
        for (int i = 0; i < 4 && !changed; i++) {
            const int d = static_cast<int>(now[i]) - static_cast<int>(pad_last_axes_[i]);
            if (d > kPadDeadband || -d > kPadDeadband || (now[i] == 128 && pad_last_axes_[i] != 128)) changed = true;
        }
        if (!changed) return;
        pad_last_buttons_ = buttons;
        for (int i = 0; i < 4; i++) pad_last_axes_[i] = now[i];
        char buf[200];
        std::snprintf(buf, sizeof buf,
                      "{\"event\":\"pad\",\"frame\":%u,\"pframe\":%u,\"buttons\":%u,\"lx\":%u,\"ly\":%u,\"rx\":%u,\"ry\":%u}\n",
                      frame, pframe, buttons, (unsigned)lx, (unsigned)ly, (unsigned)rx, (unsigned)ry);
        write_msg(buf);
    }

    void on_frame(const NavFrameTelem &telem,
                 const std::function<void()> &pause_clock,
                 const std::function<void()> &resume_clock,
                 const std::function<bool(const std::string &path, std::string &report)> &dump_fn,
                 const std::function<void()> &show_window_fn,
                 const std::function<void(const char*)> &set_title_fn,
                 const std::function<uint32_t(uint32_t addr)> &read_mem_fn,
                 bool &quit_requested) {
        if (!active_) return;

        if (recording_mode_) {
            send_telemetry(telem);
            /* online-54: a recorded (MANUAL) session dumps the screen every rec_dump_every_ frames, as a scripted run does;
             * the python side turns the reported ppm into a png. The clock is paused around the dump. */
            if (rec_dump_every_ > 0 && !rec_dump_dir_.empty() && telem.frame >= rec_dump_last_ + rec_dump_every_) {
                rec_dump_last_ = telem.frame;
                const std::string path = rec_dump_dir_ + "/rec_f" + std::to_string(telem.frame) + ".ppm";
                std::string report;
                if (pause_clock) pause_clock();
                const bool ok = dump_fn ? dump_fn(path, report) : false;
                if (resume_clock) resume_clock();
                write_msg("{\"event\":\"recording_dump\",\"ok\":" + std::string(ok ? "true" : "false") +
                          ",\"path\":\"" + json_escape(path) + "\",\"frame\":" + std::to_string(telem.frame) + "}\n");
            }
            return;
        }

        /* Screen changes inside a multi-frame step would be invisible in the one
         * reply that ends the step; report each as its own event line, ahead of
         * the reply, with the frame it happened at. */
        const bool skip_reply = step_remaining_ > 1;
        if (have_last_screen_ && telem.screen != last_screen_ && skip_reply) {
            write_msg("{\"event\":\"screen_change\",\"from\":\"" + json_escape(last_screen_) +
                      "\",\"to\":\"" + json_escape(telem.screen) +
                      "\",\"frame\":" + std::to_string(telem.frame) + "}\n");
        }
        last_screen_ = telem.screen;
        have_last_screen_ = true;

        if (step_remaining_ > 0) {
            step_remaining_--;
            if (step_remaining_ > 0) {
                return;
            }
        }

        if (pause_clock) pause_clock();
        send_telemetry(telem);

        while (active_) {
            std::string line;
            if (!read_line(line)) {
                break;
            }
            std::string cmd = get_json_str(line, "cmd");
            if (cmd == "step") {
                uint32_t frames = get_json_uint(line, "frames", 1);
                if (frames > 1) {
                    step_remaining_ = frames - 1;
                } else {
                    step_remaining_ = 0;
                }
                break;
            } else if (cmd == "input") {
                injected_input_.buttons = get_json_uint(line, "buttons", injected_input_.buttons);
                injected_input_.lx = static_cast<uint8_t>(get_json_uint(line, "lx", injected_input_.lx));
                injected_input_.ly = static_cast<uint8_t>(get_json_uint(line, "ly", injected_input_.ly));
                injected_input_.rx = static_cast<uint8_t>(get_json_uint(line, "rx", injected_input_.rx));
                injected_input_.ry = static_cast<uint8_t>(get_json_uint(line, "ry", injected_input_.ry));
                if (line.find("\"touch\"") != std::string::npos) {
                    injected_input_.touch.active = get_json_bool(line, "touch_active", injected_input_.touch.active);
                    injected_input_.touch.down = get_json_bool(line, "touch_down", injected_input_.touch.down);
                    injected_input_.touch.x = get_json_float(line, "touch_x", injected_input_.touch.x);
                    injected_input_.touch.y = get_json_float(line, "touch_y", injected_input_.touch.y);
                }
                write_msg("{\"status\":\"ok\"}\n");
            } else if (cmd == "dump_frame") {
                std::string path = get_json_str(line, "path");
                std::string report;
                bool ok = dump_fn ? dump_fn(path, report) : false;
                std::string reply = "{\"status\":\"" + std::string(ok ? "ok" : "error") +
                                    "\",\"path\":\"" + json_escape(path) +
                                    "\",\"report\":\"" + json_escape(report) + "\"}\n";
                write_msg(reply);
            } else if (cmd == "show_window") {
                if (show_window_fn) show_window_fn();
                write_msg("{\"status\":\"ok\"}\n");
            } else if (cmd == "handoff") {
                recording_mode_ = true;
                rec_dump_dir_ = get_json_str(line, "dump_dir");
                rec_dump_every_ = get_json_uint(line, "dump_every", 0);
                rec_dump_last_ = telem.frame;
                injected_input_ = NavInputState{};
                handoff_frame_ = telem.frame;
                last_recorded_frame_ = telem.frame;
                pad_last_buttons_ = 0;
                for (int i = 0; i < 4; i++) pad_last_axes_[i] = 128;
                if (set_title_fn) {
                    set_title_fn("WipEout 2048 - RECORDING [F9: JITTER MARK, F8: checkpoint (halts on replay), F10: Save & Exit]");
                }
                if (show_window_fn) show_window_fn();
                write_msg("{\"status\":\"ok\"}\n");
                break;
            } else if (cmd == "read_mem") {
                uint32_t addr = get_json_uint(line, "address", 0);
                uint32_t val = read_mem_fn ? read_mem_fn(addr) : 0;
                char reply[128];
                std::snprintf(reply, sizeof(reply),
                             "{\"status\":\"ok\",\"address\":%u,\"val_u32\":%u,\"hex\":\"0x%08x\"}\n",
                             addr, val, val);
                write_msg(reply);
            } else if (cmd == "quit") {
                quit_requested = true;
                write_msg("{\"status\":\"ok\"}\n");
                break;
            } else {
                write_msg("{\"status\":\"error\",\"message\":\"unknown command\"}\n");
            }
        }

        if (resume_clock) resume_clock();
    }

private:
    NavController() = default;
    ~NavController() { shutdown(); }

    bool active_ = false;
    int sock_fd_ = -1;
    std::string in_buf_;
    uint32_t step_remaining_ = 0;
    std::string last_screen_;
    bool have_last_screen_ = false;
    bool recording_mode_ = false;
    std::string rec_dump_dir_;
    uint32_t rec_dump_every_ = 0;
    uint32_t rec_dump_last_ = 0;
    uint32_t handoff_frame_ = 0;
    uint32_t last_recorded_frame_ = 0;
    uint32_t last_telem_frame_ = 0;
    static constexpr int kPadDeadband = 3;
    uint32_t pad_last_buttons_ = 0;
    uint8_t pad_last_axes_[4] = {128, 128, 128, 128};
    NavInputState injected_input_;
};

} // namespace nav

#endif // PORT_NAV_PROTOCOL_H

