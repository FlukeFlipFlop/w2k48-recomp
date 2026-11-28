// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 w2k48-recomp contributors
// Parts derived from Vita3K (https://github.com/Vita3K/Vita3K), GPL-2.0-or-later.

/* The emulator-only symbols the ported renderer references, as link-level stubs.
 *
 * The port keeps Vita3K's headers unmodified, so everything here is compiled against the very
 * declarations the emulator uses and the compiler checks the signatures. What is replaced is only
 * the *implementation*, and only for things that belong to the emulator rather than to the
 * renderer:
 *
 *   1. `overlay::*` - the emulator's on-screen overlay system (SDF text, the performance overlay,
 *      the pause menu, the common dialog, the shader-compile notice). None of it is meaningful in
 *      a recompiler runtime: the renderer only reaches for it to draw its own HUD, and every such
 *      call is guarded by `State::overlay_manager`, which the port leaves null. The stubs exist so
 *      the calls the renderer compiles in still resolve.
 *   2. `overlay::fontmgr::s_*` - static font/language state the port has no font for.
 *
 * Every stub is either a no-op for something the port has no concept of, or a loud failure. The
 * list is repeated in docs/notes/renderer-port.md, so nothing here can hide.
 *
 * The shader module is no longer part of that list: it is compiled in (R2), and the three entry
 * points the Vulkan backend calls are Vita3K's own.
 */

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <util/log.h>

#include <app/session_controller.h>
#include <dialog/state.h>
#include <overlay/common_dialog.h>
#include <overlay/compiled_resource.h>
#include <overlay/controls.h>
#include <overlay/display_manager.h>
#include <overlay/font.h>
#include <overlay/overlay.h>
#include <overlay/pause_overlay.h>
#include <overlay/perf_overlay.h>
#include <overlay/shader_compile_notice.h>
#include <overlay/shader_precompile_progress.h>

/* --------------------------------------------------------------------- the overlay system */

namespace overlay {

/* The overlay manager: a container of overlays, driven by the GUI. The port never creates one and
 * never sets `renderer::State::overlay_manager`, so none of this is called at run time; it is
 * defined so the renderer's guarded calls link. */
void display_manager::on_overlay_activated(const std::shared_ptr<overlay> &item) {
    (void)item;
}

void display_manager::on_overlay_removed(const std::shared_ptr<overlay> &item) {
    (void)item;
}

bool display_manager::remove_type(uint32_t type_id) {
    (void)type_id;
    return false;
}

void display_manager::lock_shared() const {
}

void display_manager::unlock_shared() const {
}

void display_manager::attach_thread_input(const std::string_view &name,
                                          std::shared_ptr<user_interface> target, uint32_t priority,
                                          std::function<void()> on_input_loop_enter,
                                          std::function<void(int32_t)> on_input_loop_exit,
                                          std::function<int32_t()> input_loop_override) {
    (void)name;
    (void)target;
    (void)priority;
    (void)on_input_loop_enter;
    (void)on_input_loop_exit;
    (void)input_loop_override;
}

/* The overlay widgets the renderer names by type. Constructing them is harmless (they are plain
 * data); the port just never draws them. */
perf_overlay::perf_overlay() = default;

void perf_overlay::set_detail_level(perf_detail_level level) {
    (void)level;
}

void perf_overlay::set_position(screen_quadrant quadrant) {
    (void)quadrant;
}

void perf_overlay::set_fps_data(uint32_t fps, uint32_t avg_fps, uint32_t min_fps, uint32_t max_fps,
                                uint32_t ms_per_frame, const float *fps_values,
                                uint32_t fps_values_count, uint32_t fps_offset) {
    (void)fps;
    (void)avg_fps;
    (void)min_fps;
    (void)max_fps;
    (void)ms_per_frame;
    (void)fps_values;
    (void)fps_values_count;
    (void)fps_offset;
}

shader_compile_notice::shader_compile_notice() = default;

void shader_compile_notice::update_count(uint32_t total_compiled, bool is_vulkan) {
    (void)total_compiled;
    (void)is_vulkan;
}

bool shader_compile_notice::should_hide() const { return true; }

shader_precompile_progress::shader_precompile_progress() = default;

void shader_precompile_progress::set_progress(int done, int total) {
    (void)done;
    (void)total;
}

void shader_precompile_progress::set_background_only() {
}

void shader_precompile_progress::set_background_image(std::unique_ptr<image_info> img) {
    (void)img;
}

common_dialog_overlay::common_dialog_overlay() = default;

bool common_dialog_overlay::poll_dialog(DialogState &dialog, int date_format, int sys_button) {
    (void)dialog;
    (void)date_format;
    (void)sys_button;
    return false;
}

pause_overlay::pause_overlay(app::AppSessionController &session_controller)
    : m_session_controller(session_controller) {
}

bool pause_overlay::poll_dialog(DialogState &dialog, int date_format, int sys_button) {
    (void)dialog;
    (void)date_format;
    (void)sys_button;
    return false;
}

/* Fonts: the port has no font stack, so the glyph table is empty and no font dirs are registered.
 * The renderer only asks for glyph data while rasterising overlay text, which it never does here. */
const std::vector<std::uint8_t> &font::get_glyph_data() const {
    static const std::vector<std::uint8_t> empty;
    return empty;
}

std::vector<std::string> fontmgr::s_system_font_dirs;
std::string fontmgr::s_firmware_font_dir;
int fontmgr::s_system_lang = 0;

/* The widget resources (fonts, icons) an overlay theme would load. Nothing loads them. */
void resource_config::load_files() {
}

void resource_config::free_resources() {
}

void resource_config::set_icons_dir(const std::string &dir) {
    (void)dir;
}

void compiled_resource::sdf_config_t::transform(const areaf &target_viewport,
                                                const sizef &virtual_viewport) {
    (void)target_viewport;
    (void)virtual_viewport;
}

float compiled_resource::command_config::get_sinus_value() const { return 0.0f; }

image_info::image_info(const std::string &filename, bool grayscaled) {
    (void)filename;
    (void)grayscaled;
}

} // namespace overlay


/* ------------------------------------------------------------- the overlay widgets */

/* `overlay_element` is the base every overlay widget derives from, and its members (label,
 * rounded_rect, graph, image_view) are constructed as part of the widget stubs below, so these
 * have to exist for the vtables to be emitted at all. All bodies are trivial: the port never
 * creates an overlay, so none of them runs. */
namespace overlay {

void overlay_element::refresh() {
    m_is_compiled = false;
}

void overlay_element::translate(int16_t offset_x, int16_t offset_y) {
    x = static_cast<int16_t>(x + offset_x);
    y = static_cast<int16_t>(y + offset_y);
    m_is_compiled = false;
}

void overlay_element::scale(float factor_x, float factor_y, bool origin_scaling) {
    (void)factor_x;
    (void)factor_y;
    (void)origin_scaling;
    m_is_compiled = false;
}

void overlay_element::set_pos(int16_t pos_x, int16_t pos_y) {
    x = pos_x;
    y = pos_y;
    m_is_compiled = false;
}

void overlay_element::set_size(uint16_t size_w, uint16_t size_h) {
    w = size_w;
    h = size_h;
    m_is_compiled = false;
}

void overlay_element::set_padding(uint16_t left, uint16_t right, uint16_t top, uint16_t bottom) {
    padding_left = left;
    padding_right = right;
    padding_top = top;
    padding_bottom = bottom;
    m_is_compiled = false;
}

void overlay_element::set_padding(uint16_t padding) {
    set_padding(padding, padding, padding, padding);
}

void overlay_element::set_margin(uint16_t left, uint16_t top) {
    margin_left = left;
    margin_top = top;
    m_is_compiled = false;
}

void overlay_element::set_margin(uint16_t margin) {
    set_margin(margin, margin);
}

void overlay_element::set_text(std::string_view text_view) {
    /* No font stack and no text layout in the port; the string is kept as code points so a caller
     * that only reads it back sees something consistent. */
    text.assign(text_view.begin(), text_view.end());
    m_is_compiled = false;
}

void overlay_element::set_unicode_text(std::u32string_view text_view) {
    text.assign(text_view.begin(), text_view.end());
    m_is_compiled = false;
}

void overlay_element::set_font(const char *font_name, uint16_t font_size, bool bold) {
    (void)font_name;
    (void)font_size;
    (void)bold;
    m_is_compiled = false;
}

void overlay_element::align_text(text_align align) {
    alignment = align;
    m_is_compiled = false;
}

void overlay_element::set_wrap_text(bool state) {
    wrap_text = state;
    m_is_compiled = false;
}

font *overlay_element::get_font() const {
    return font_ref;
}

std::vector<vertex> overlay_element::render_text(const char32_t *string, float text_x, float text_y) {
    (void)string;
    (void)text_x;
    (void)text_y;
    return {};
}

compiled_resource &overlay_element::get_compiled() {
    return compiled_resources;
}

compiled_resource &rounded_rect::get_compiled() { return compiled_resources; }

compiled_resource &ellipse::get_compiled() { return compiled_resources; }

compiled_resource &image_view::get_compiled() { return compiled_resources; }


/* `graph` declares its own constructor (it sizes its datapoint ring); the port keeps the count it
 * was told and nothing else. */
graph::graph() = default;

compiled_resource &graph::get_compiled() { return compiled_resources; }

void graph::set_pos(int16_t pos_x, int16_t pos_y) {
    overlay_element::set_pos(pos_x, pos_y);
}

void graph::set_size(uint16_t size_w, uint16_t size_h) {
    overlay_element::set_size(size_w, size_h);
}

void graph::set_font(const char *font_name, uint16_t font_size, bool bold) {
    overlay_element::set_font(font_name, font_size, bold);
}

void graph::update() {
}

void graph::record_datapoint(float datapoint, bool update_metrics) {
    (void)datapoint;
    (void)update_metrics;
}

void graph::set_title(const char *title) { (void)title; }
void graph::set_font_size(uint16_t font_size) { (void)font_size; }
void graph::set_count(uint32_t datapoint_count) { (void)datapoint_count; }
void graph::set_color(color4f color) { (void)color; }
void graph::set_guide_interval(float guide_interval) { (void)guide_interval; }
void graph::set_labels_visible(bool show_min_max, bool show_1p_avg) {
    (void)show_min_max;
    (void)show_1p_avg;
}
void graph::set_one_percent_sort_high(bool sort_1p_high) { (void)sort_1p_high; }

/* `graph`'s base is the widget that actually owns the buffer; the port keeps no data. */

image_info::~image_info() = default;

/* The input loop a modal overlay would run; there is no input thread in the port. */
void user_interface::close(bool use_callback, bool stop_pad_interception) {
    (void)use_callback;
    (void)stop_pad_interception;
}

void common_dialog_overlay::update(uint64_t timestamp_us) { (void)timestamp_us; }
compiled_resource common_dialog_overlay::get_compiled() { return {}; }
void common_dialog_overlay::on_button_pressed(pad_button button_press, bool is_auto_repeat) {
    (void)button_press;
    (void)is_auto_repeat;
}
void common_dialog_overlay::on_touch_pressed(float vx, float vy) {
    (void)vx;
    (void)vy;
}

compiled_resource pause_overlay::get_compiled() { return {}; }
void pause_overlay::on_button_pressed(pad_button button_press, bool is_auto_repeat) {
    (void)button_press;
    (void)is_auto_repeat;
}
void pause_overlay::on_touch_pressed(float vx, float vy) {
    (void)vx;
    (void)vy;
}

compiled_resource perf_overlay::get_compiled() { return {}; }
compiled_resource shader_compile_notice::get_compiled() { return {}; }
compiled_resource shader_precompile_progress::get_compiled() { return {}; }

/* The animation classes are members of the dialogs above; their bodies are the state machine the
 * port never runs. */
void animation_color_interpolate::apply(compiled_resource &resource) { (void)resource; }
void animation_color_interpolate::reset(uint64_t start_timestamp_us) { (void)start_timestamp_us; }
void animation_color_interpolate::update(uint64_t timestamp_us) { (void)timestamp_us; }

void animation_scale::apply(compiled_resource &resource) { (void)resource; }
void animation_scale::reset(uint64_t start_timestamp_us) { (void)start_timestamp_us; }
void animation_scale::update(uint64_t timestamp_us) { (void)timestamp_us; }

} // namespace overlay

/* ---------------------------------------------------------------------- the shader module */

/* There is nothing here for `shader::*` any more: the GXP -> SPIR-V translator is compiled in from
 * Vita3K's own sources (`vita3k/shader/src`, see CMakeLists.txt), so `convert_gxp`,
 * `usse::get_attribute_informations` and `usse::get_uniform_buffer_sizes` are the emulator's own
 * implementations. They were stubs until R2; the batch tool that drives them over the whole
 * program census is `src/renderer/src/shader_batch_main.cpp`. */
