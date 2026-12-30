// fpvDROID desktop: the menu's View tab: how the picture is laid out on its part of the window, and how much is said beside
// it. The Android app's MenuView.kt (buildViewPage), without what only a phone has (goggles, the screen's brightness).
#include <cmath>

#include "dialogs.h"
#include "pages.h"

namespace kp::desk::pages {

using namespace ui;

void ViewPage::draw(Context &c, const Box &at) {
  Page p("view", at, page_pad(at));
#if defined(__linux__)
  const auto &monitors = c.window.monitors;
  const auto selected = std::find_if(monitors.begin(), monitors.end(), [&](const auto &m) {
    return m.key == c.s.clean_monitor;
  });
  const bool available = selected != monitors.end();
  bool enabled = c.s.clean_enabled;
  const bool can_start = available || (c.s.clean_monitor.empty() && !monitors.empty());
  if (p.toggle(tr(Txt::clean_video), tr(enabled && !c.window.clean_active ? Txt::clean_inactive : Txt::clean_video_detail),
               &enabled, enabled || can_start)) {
    c.set([&](Settings &s) {
      s.clean_enabled = enabled;
      if (enabled && s.clean_monitor.empty()) s.clean_monitor = monitors.front().key;
    });
  }
  p.line();
  const auto detail = available ? selected->label : c.s.clean_monitor.empty() && !monitors.empty()
                                                     ? monitors.front().label : tr(Txt::clean_missing);
  if (button(p, tr(Txt::clean_monitor), detail, tr(Txt::clean_choose), !monitors.empty())) {
    std::vector<std::string> labels;
    for (const auto &m : monitors) labels.push_back(m.label);
    ask_choice(tr(Txt::clean_monitor), labels, available ? int(selected - monitors.begin()) : -1,
               [monitors, store = &c.store](int i) {
                 store->update([&](Settings &s) { s.clean_monitor = monitors.at(static_cast<size_t>(i)).key; });
               });
  }
  p.line();
  const auto detail_camera = c.s.virtual_camera && !c.window.camera_status.empty()
                                 ? c.window.camera_status : tr(Txt::virtual_camera_detail);
  toggle(p, c, Txt::virtual_camera, detail_camera, &Settings::virtual_camera);
  p.line();
#endif
  int wide = c.s.wide;
  if (p.choice(tr(Txt::aspect_ratio), tr(Txt::aspect_ratio_detail), 150, {"4:3", "16:9"}, &wide)) {
    c.set([&](Settings &s) { s.wide = wide == 1; });
    c.on.view();
  }
  p.line();
  static constexpr Txt kFits[] = {Txt::scaling_fit_detail, Txt::scaling_stretch_detail, Txt::scaling_crop_detail};
  if (choice(p, c, Txt::scaling, tr(kFits[c.s.fit >= 0 && c.s.fit < 3 ? c.s.fit : 0]), 216,
             {tr(Txt::scaling_fit), tr(Txt::scaling_stretch), tr(Txt::scaling_crop)}, &Settings::fit))
    c.on.view();
  p.line();
  float scale = c.s.scale;
  if (p.slider(tr(Txt::size), tr(Txt::size_detail, {std::lround(scale * 100)}),
               {Settings::kScaleMin, Settings::kScaleMax, 1, false, 0.05f}, &scale)
          .changed) {
    c.set([&](Settings &s) { s.scale = scale; });
    c.on.view();
  }
  p.line();
  // (the section is away while the menu is open: it comes with its figures as the menu closes)
  choice(p, c, Txt::info_detail, tr(Txt::info_detail_detail), 240,
         {tr(Txt::info_detail_none), tr(Txt::info_detail_minimal), tr(Txt::info_detail_full)}, &Settings::info_detail);
  tooltip(hint(Txt::shortcut_info, Txt::shortcut_info_keys));
}

}  // namespace kp::desk::pages
