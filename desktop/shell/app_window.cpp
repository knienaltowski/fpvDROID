#include "app_window.h"

#include <SDL3/SDL.h>
#if defined(__APPLE__)
#include <SDL3/SDL_metal.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <future>
#include <mutex>
#include <optional>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "app/session.h"
#include "app/text.h"
#include "app/versions.h"
#include "display/screen.h"
#include "frame.h"
#include "log.h"
#include "native_engine.h"
#include "platform/platform.h"
#include "record/recorder.h"
#include "shots.h"
#include "ui/host.h"
#include "ui/menu.h"
#include "ui/sdl_input.h"

namespace kp::desk {

namespace {

constexpr int kLeastW = 640, kLeastH = 400;  // of the window, dp
constexpr double kPollS = 0.25, kPointerS = 3;
constexpr double kEndS = 14;  // for all of the closing: Session::stop() has 10 of them
constexpr double kClipEndS = 3;  // ... and a clip that is still being saved after those

double now_s() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

// Now, with whatever still runs left as it is
[[noreturn]] void end_process(int code) {
  std::fflush(stderr);
#if defined(_WIN32)
  TerminateProcess(GetCurrentProcess(), static_cast<UINT>(code));
#endif
  std::_Exit(code);
}

// How high a window's title bar is, with the edge over it, on a screen of that scale
int title_bar([[maybe_unused]] float scale) {
#if defined(_WIN32)
  RECT r{};
  if (AdjustWindowRectExForDpi(&r, WS_OVERLAPPEDWINDOW, FALSE, 0, UINT(std::lround(96 * scale)))) return int(-r.top);
#endif
  return 32;  // (about: nobody says there)
}

// A folder as the system's own windows write it
std::string as_shown(std::string path) {
#if defined(_WIN32)
  std::replace(path.begin(), path.end(), '/', '\\');
#endif
  return path;
}

// The folder chosen in the system's dialog, which may outlive the window
struct Picked {
  std::mutex m;
  std::string folder;
};

// SDL display names may repeat (two identical panels). The one-based index is always unique.
SDL_DisplayID displays(const std::string &wanted) {
  int n = 0;
  auto *ids = SDL_GetDisplays(&n);
  SDL_DisplayID match = 0;
  bool ambiguous = false;
  for (int i = 0; i < n; ++i) {
    const char *name = SDL_GetDisplayName(ids[i]);
    if (wanted.empty()) {
      SDL_Rect r{};
      SDL_GetDisplayBounds(ids[i], &r);
      const auto *mode = SDL_GetCurrentDisplayMode(ids[i]);
      std::printf("%d  %s  %dx%d @ %.2f Hz  (%d,%d)\n", i+1, name ? name : "?",
                  mode ? mode->w : r.w, mode ? mode->h : r.h, mode ? mode->refresh_rate : 0., r.x, r.y);
    } else if (wanted == std::to_string(i+1)) {
      match = ids[i];
      ambiguous = false;
      break;
    } else if (name && wanted == name) {
      ambiguous = match != 0;
      match = ids[i];
    }
  }
  SDL_free(ids);
  return ambiguous ? 0 : match;
}

struct OutputChoice {
  SDL_DisplayID id;
  WindowInfo::Monitor monitor;
};

std::vector<OutputChoice> output_choices(const std::string &saved) {
  std::vector<OutputChoice> choices;
  int count = 0;
  auto *ids = SDL_GetDisplays(&count);
  for (int i = 0; i < count; ++i) {
    const auto id = ids[i];
    const auto *mode = SDL_GetCurrentDisplayMode(id);
    const char *name = SDL_GetDisplayName(id);
    SDL_Rect bounds{};
    if (!name || !mode || !SDL_GetDisplayBounds(id, &bounds)) continue;
    // Keep a saved position-qualified choice when its identical neighbour disappears.
    const std::string positioned = std::string(name) + " (" + std::to_string(bounds.x) + ", " +
                                   std::to_string(bounds.y) + ")";
    const std::string key = saved == positioned || displays(name) != id ? positioned : name;
    const auto label = key + " · " + std::to_string(mode->w) + "×" + std::to_string(mode->h) +
                       " · " + std::to_string(std::lround(mode->refresh_rate)) + " Hz";
    choices.push_back({id, {key, label}});
  }
  SDL_free(ids);
  // Mirrored outputs may share both the name and the desktop position.
  const auto all = choices;
  std::erase_if(choices, [&](const OutputChoice &a) {
    return std::count_if(all.begin(), all.end(), [&](const OutputChoice &b) {
      return a.monitor.key == b.monitor.key;
    }) > 1;
  });
  return choices;
}

// Own the SDL window and its render thread together. A timed-out detach is
// still queued. Keep the native surface untouched until the renderer confirms it.
struct CleanWindow {
  std::unique_ptr<Screen> screen;
  SDL_Window *window = nullptr;
  bool attached = false, pending = false;

  bool open(SDL_DisplayID target) {
    // Choose the output at creation. Wayland cannot place an ordinary top-level window by coordinates.
    const auto props = SDL_CreateProperties();
    if (!props) return false;
    const int pos = SDL_WINDOWPOS_CENTERED_DISPLAY(target);
    SDL_SetStringProperty(props, SDL_PROP_WINDOW_CREATE_TITLE_STRING, "fpvDROID - clean");
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_X_NUMBER, pos);
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_Y_NUMBER, pos);
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, 960);
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, 540);
    SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_HIGH_PIXEL_DENSITY_BOOLEAN, true);
    SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_FULLSCREEN_BOOLEAN, true);
    window = SDL_CreateWindowWithProperties(props);
    SDL_DestroyProperties(props);
    return window != nullptr;
  }

  bool active() const {
    return attached && !pending && !screen->status().display.empty() && screen->trouble().empty();
  }

  void update(const NativeWindow &native) {
    if (pending) return;
    if (SDL_GetWindowFlags(window) & (SDL_WINDOW_HIDDEN | SDL_WINDOW_MINIMIZED)) {
      pause();
      return;
    }
    int w = 0, h = 0;
    if (!SDL_GetWindowSizeInPixels(window, &w, &h) || w <= 0 || h <= 0) return;
    if (!attached) {
      attached = true;
      if (!screen->attach(native, w, h)) {
        pause();
        return;
      }
    } else screen->resize(w, h);
    screen->redraw();
  }

  bool pause() {
    if (pending) return false;
    if (std::exchange(attached, false)) pending = !screen->detach();
    return !pending;
  }

  bool close() {
    if (pending && screen->detached()) pending = false;
    if (!pause()) return false;
    if (window) SDL_DestroyWindow(std::exchange(window, nullptr));
    return true;
  }
};

class AppWindow {
public:
  AppWindow(const Command &c, std::shared_ptr<SettingsStore> settings, SystemPorts system, OneApp &one,
            std::function<void(const Turn &)> look)
      : _command(c), _settings(std::move(settings)), _system(std::move(system)), _one(one), _look(std::move(look)) {}
  std::string open();
  void run();
  void end();

private:
  static bool SDLCALL watch(void *me, SDL_Event *e) {
    auto *w = static_cast<AppWindow *>(me);
    if (e->type >= SDL_EVENT_WINDOW_FIRST && e->type <= SDL_EVENT_WINDOW_LAST &&
        e->window.windowID != SDL_GetWindowID(w->_window)) {
      if (w->_wayland && w->_video.window && e->window.windowID == SDL_GetWindowID(w->_video.window) &&
          (e->type == SDL_EVENT_WINDOW_RESTORED || e->type == SDL_EVENT_WINDOW_LEAVE_FULLSCREEN))
        w->_video.pause();
      return true;
    }
    if (!w->_wayland) w->at_once(*e);
    else if (e->type == SDL_EVENT_WINDOW_RESTORED || e->type == SDL_EVENT_WINDOW_LEAVE_FULLSCREEN) w->put_aside();
    return true;
  }

  // ---- the window ----
  bool make_window();
  float unit() const;  // how many of the desktop's units a dp is: 1.5 on Windows at 150 %, 1 where the units are scaled
  NativeWindow native(SDL_Window *window = nullptr) const;
  void sync_output();
  void disable_output();
  bool open_output();
  void update_output();
  void close_output();
  void attach();
  bool put_aside();
  void at_once(const SDL_Event &e);
  void on_event(const SDL_Event &e);
  void on_key(const SDL_KeyboardEvent &k);
  void window_changed();
  void resized();
  void full_screen(bool on);
  bool is_full() const { return SDL_GetWindowFlags(_window) & SDL_WINDOW_FULLSCREEN; }
  void show();
  void keep_place();
  void pointer_moved(float x, float y);
  void hide_pointer(double now);

  // ---- the turns ----
  double next_wake(double now) const;
  bool can_draw() const { return _shown && _w > 0 && _h > 0; }
  void tick();
  void hold_screen();
  void poll(double now);
  void frame(double now);
  void wake();  // any thread
  void pick_clips_folder();

  const Command _command;
  std::shared_ptr<SettingsStore> _settings;
  const SystemPorts _system;
  OneApp &_one;
  const std::function<void(const Turn &)> _look;

  SDL_Window *_window = nullptr;
#if defined(__APPLE__)
  SDL_MetalView _metal = nullptr;
#endif
  UiHost _host;
  std::unique_ptr<SdlInput> _input;
  Shots _shots;
  // each uses those before it, and goes first
  std::unique_ptr<Screen> _screen;
  SDL_DisplayID _target = 0;
  bool _refresh_monitors = true;
  std::string _requested;
  std::vector<OutputChoice> _choices;
  CleanWindow _video;
  std::string _unique_name;
  double _check_output_at = 0;
  bool _retried_output = false;
  std::unique_ptr<Recorder> _recorder;
  std::unique_ptr<NativeEngine> _engine;
  std::unique_ptr<Session> _session;
  std::unique_ptr<BusWatch> _bus;
  std::unique_ptr<Menu> _menu;

  int _w = 0, _h = 0;  // px
  bool _quit = false, _ended = false, _attached = false, _shown = false, _wayland = false;
  bool _dirty = true, _in_tick = false, _in_frame = false;
  std::optional<bool> _want_full;  // asked for by the menu, while a frame of it was being built
  std::shared_ptr<const AppState> _state;
  WindowInfo _info;
  SettledPath _path;
  TypedChannel _typed;
  std::string _title;
  uint64_t _titled = ~0ull;  // the settings' revision it is of
  std::future<std::pair<std::string, std::string>> _folders;  // WindowInfo's: one on a network may take its time
  double _begun_t = 0, _poll_t = 0;
  float _pointer_x = -1, _pointer_y = -1;
  double _pointer_t = 0;  // when it last moved, or the menu went away
  bool _pointer_hidden = false;
  bool _on_picture = false;  // the last press of the left button was on the picture: the menu has not taken it
  size_t _shots_taken = 0;
  int _frames = 0;  // of the menu

  // from other threads
  uint32_t _wake_event = 0;
  std::atomic<bool> _woken{false};
  std::atomic<bool> _hold_screen{false};
  std::shared_ptr<Picked> _picked = std::make_shared<Picked>();
};

// ---- its beginning ----

std::string AppWindow::open() {
  _begun_t = now_s();
  if (!make_window()) return SDL_GetError();
  _wake_event = SDL_RegisterEvents(1);
  _input = std::make_unique<SdlInput>(_window, _host);
  _screen = std::make_unique<Screen>(_command.shots.empty() ? Screen::Factory(make_display) : _shots.factory(),
                                     present_thread_starts, "main ");
  if (_target) _video.screen = std::make_unique<Screen>(make_display, present_thread_starts, "clean ");
  _recorder = make_recorder();
  _engine = std::make_unique<NativeEngine>(*_screen, *_recorder, _video.screen.get());
  _engine->camera_status(_settings->get().virtual_camera);
  SystemPorts system = _system;
#if defined(__linux__)
  system.keep_screen_on = [this](bool on) { _hold_screen = on, wake(); };
#endif
  _session = std::make_unique<Session>(*_engine, *_recorder, *_settings, std::move(system), [this] { wake(); });
  _state = _session->state();
  _menu = std::make_unique<Menu>(*_settings, *_session);
  _menu->on_fullscreen = [this](bool on) { _want_full = on; };
  _menu->on_pick_clips_folder = [this] { pick_clips_folder(); };
  _folders = std::async(std::launch::async, [videos = _system.videos_folder, downloads = _system.downloads_folder] {
    return std::pair(as_shown(videos() + "/fpvDROID"), as_shown(downloads() + "/fpvDROID"));
  });

  SDL_AddEventWatch(watch, this);
  on_session_end(_window, [this] {
    end();
    end_process(0);
  });
  resized();  // (its first size, and the menu's first frame)
  SDL_ShowWindow(_window);
  window_changed();  // (and the picture's display with it)
  if (_target) {
    if (!open_output()) {
      KP_LOGW("clean: %s", SDL_GetError());
      close_output();
    } else if (!_command.clean_output.empty()) {
      _settings->update([&](Settings &s) {
        s.clean_enabled = true;
        s.clean_monitor = _requested;
      });
    }
  }
  _session->start();
  _bus = watch_bus([this] { _session->bus_changed(); });
  if (_command.test_card) {
    _screen->test_card(true);
    if (_video.screen) _video.screen->test_card(true);
  }
  return "";
}

bool AppWindow::make_window() {
  SDL_SetAppMetadata("fpvDROID", app_version().c_str(), "fpvdroid");  // (on Linux also what the desktop knows it by)
  SDL_SetHint(SDL_HINT_WINDOWS_ERASE_BACKGROUND_MODE, "never");
  SDL_SetHint(SDL_HINT_VIDEO_METAL_AUTO_RESIZE_DRAWABLE, "0");  // (display_metal.mm does, on the thread that draws)
#if defined(__linux__)
  SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "wayland,x11");  // (by itself SDL takes X11 on Sway and others: no tearing there)
  SDL_SetHint(SDL_HINT_SCREENSAVER_INHIBIT_ACTIVITY_NAME, "Live video");  // (hold_screen(): some desktops show it)
#endif
#if !defined(__APPLE__)
  SDL_SetHint(SDL_HINT_MOUSE_FOCUS_CLICKTHROUGH, "1");  // a click that brings the window to the front counts
#endif
  if (_command.quit_after > 0) SDL_SetHint(SDL_HINT_WINDOW_ACTIVATE_WHEN_SHOWN, "0");  // (a test, beside other work)
#if defined(__linux__)
  SDL_SetHint(SDL_HINT_VIDEO_MINIMIZE_ON_FOCUS_LOSS, "0");
#endif
  if (!SDL_Init(SDL_INIT_VIDEO)) return false;
  if (!_command.clean_output.empty()) {
    _target = displays(_command.clean_output);
    if (_target) {
      const char *name = SDL_GetDisplayName(_target);
      if (name && displays(name) == _target) _unique_name = name;
    }
    if (!_target) return SDL_SetError("Unknown or ambiguous output: %s (see --list-displays)", _command.clean_output.c_str());
  }
  SDL_EnableScreenSaver();  // (SDL keeps the screen on by itself; here the rules say when: keep_screen_on)
#if !defined(_WIN32)
  std::signal(SIGHUP, [](int) { std::raise(SIGTERM); });  // (which SDL makes SDL_EVENT_QUIT of, as of SIGINT)
#endif

  Settings s = _settings->get();
#if defined(__linux__)
  for (const auto &choice : output_choices(s.clean_monitor)) {
    if (_target && choice.id == _target) {
      _requested = choice.monitor.key;
      break;
    }
    if (_command.clean_output.empty() && s.clean_enabled && choice.monitor.key == s.clean_monitor) {
      _target = choice.id;
      _requested = s.clean_monitor;
      _unique_name = displays(_requested) == _target ? _requested : "";
      break;
    }
  }
#endif
  std::vector<ScreenArea> screens;
  int n = 0;
  float main_scale = 1;
  if (SDL_DisplayID *ids = SDL_GetDisplays(&n)) {  // (the main one first)
    for (int i = 0; i < n; i++)
      if (SDL_Rect r; SDL_GetDisplayUsableBounds(ids[i], &r))
        screens.push_back({{r.x, r.y, r.w, r.h}, title_bar(SDL_GetDisplayContentScale(ids[i]))});
#if defined(_WIN32)
    if (n) main_scale = std::max(1.f, SDL_GetDisplayContentScale(ids[0]));
#endif
    SDL_free(ids);
  }
  Area at{s.window_x, s.window_y, s.window_w, s.window_h};
  if (at.x == -1 && at.y == -1)  // never yet anywhere: the settings' size is one in dp
    at.w = int(float(at.w) * main_scale), at.h = int(float(at.h) * main_scale);
  if (_command.width > 0) at.w = _command.width, at.h = _command.height;
  at = window_area(at, screens, 320, 200);
  if (_target) {
    SDL_Point middle{at.x + at.w/2, at.y + at.h/2};
    if (SDL_GetDisplayForPoint(&middle) == _target) {
      int count = 0;
      auto *other = SDL_GetDisplays(&count);
      for (int i = 0; i < count; ++i) {
        SDL_Rect r{};
        if (other[i] == _target || !SDL_GetDisplayUsableBounds(other[i], &r)) continue;
        at.w = std::min(at.w, r.w);
        at.h = std::min(at.h, r.h);
        at.x = r.x + (r.w-at.w)/2;
        at.y = r.y + (r.h-at.h)/2;
        s.fullscreen = false;
        break;
      }
      SDL_free(other);
    }
  }

  const SDL_PropertiesID p = SDL_CreateProperties();
  SDL_SetStringProperty(p, SDL_PROP_WINDOW_CREATE_TITLE_STRING, raw(Txt::app_name));
  SDL_SetNumberProperty(p, SDL_PROP_WINDOW_CREATE_X_NUMBER, at.x);
  SDL_SetNumberProperty(p, SDL_PROP_WINDOW_CREATE_Y_NUMBER, at.y);
  SDL_SetNumberProperty(p, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, at.w);
  SDL_SetNumberProperty(p, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, at.h);
  SDL_SetBooleanProperty(p, SDL_PROP_WINDOW_CREATE_RESIZABLE_BOOLEAN, true);
  SDL_SetBooleanProperty(p, SDL_PROP_WINDOW_CREATE_HIGH_PIXEL_DENSITY_BOOLEAN, true);
  SDL_SetBooleanProperty(p, SDL_PROP_WINDOW_CREATE_HIDDEN_BOOLEAN, true);
  SDL_SetBooleanProperty(p, SDL_PROP_WINDOW_CREATE_MAXIMIZED_BOOLEAN, s.maximized && _command.width == 0);
  SDL_SetBooleanProperty(p, SDL_PROP_WINDOW_CREATE_FULLSCREEN_BOOLEAN,
                         _command.fullscreen || (s.fullscreen && _command.width == 0));
#if defined(__APPLE__)
  SDL_SetBooleanProperty(p, SDL_PROP_WINDOW_CREATE_METAL_BOOLEAN, true);
#endif
  _window = SDL_CreateWindowWithProperties(p);
  SDL_DestroyProperties(p);
  if (!_window) return false;
#if defined(__APPLE__)
  _metal = SDL_Metal_CreateView(_window);
  if (!_metal) return false;
#endif
  _wayland = native().kind == NativeWindow::Kind::Wayland;
  SDL_SetWindowMinimumSize(_window, int(kLeastW * unit()), int(kLeastH * unit()));
  dark_title(_window);
  return true;
}

float AppWindow::unit() const {
  const float scale = SDL_GetWindowDisplayScale(_window), density = SDL_GetWindowPixelDensity(_window);
  return scale > 0 && density > 0 ? scale / density : 1;
}

NativeWindow AppWindow::native(SDL_Window *window) const {
  [[maybe_unused]] const SDL_PropertiesID p = SDL_GetWindowProperties(window ? window : _window);
#if defined(_WIN32)
  return {NativeWindow::Kind::Win32, SDL_GetPointerProperty(p, SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr), nullptr};
#elif defined(__APPLE__)
  return {NativeWindow::Kind::Metal, SDL_Metal_GetLayer(_metal), nullptr};
#else
  if (void *surface = SDL_GetPointerProperty(p, SDL_PROP_WINDOW_WAYLAND_SURFACE_POINTER, nullptr))
    return {NativeWindow::Kind::Wayland, surface,
            SDL_GetPointerProperty(p, SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, nullptr)};
  if (const Sint64 xid = SDL_GetNumberProperty(p, SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0))
    return {NativeWindow::Kind::X11, reinterpret_cast<void *>(static_cast<uintptr_t>(xid)),
            SDL_GetPointerProperty(p, SDL_PROP_WINDOW_X11_DISPLAY_POINTER, nullptr)};
  return {};
#endif
}

// Apply the menu's settings outside the UI frame. Keep the Screen alive after detach:
// the decoder may still be finishing a post on the old pointer.
void AppWindow::sync_output() {
#if defined(__linux__)
  if (_video.pending) {
    if (!_video.screen->detached()) return;
    close_output();
    _requested.clear();
    _refresh_monitors = true;
  }
  const Settings s = _settings->get();
  const bool refresh = std::exchange(_refresh_monitors, false);
  if (refresh) {
    _choices = output_choices(s.clean_monitor);
    _info.monitors.clear();
    const auto controls = SDL_GetDisplayForWindow(_window);
    for (const auto &choice : _choices)
      if (choice.id != controls || choice.id == _target) _info.monitors.push_back(choice.monitor);
  }
  const std::string wanted = s.clean_enabled ? s.clean_monitor : "";
  if (wanted == _requested && (!refresh || _video.window || wanted.empty())) return;
  _requested = wanted;
  _dirty = true;
  close_output();
  if (_video.pending || wanted.empty()) return;
  for (const auto &choice : _choices) {
    if (choice.monitor.key != wanted || choice.id == SDL_GetDisplayForWindow(_window)) continue;
    _target = choice.id;
    _unique_name = displays(wanted) == _target ? wanted : "";
    if (!_video.screen) _video.screen = std::make_unique<Screen>(make_display, present_thread_starts, "clean ");
    _engine->start_clean(*_video.screen, s);
    if (!open_output()) {
      KP_LOGW("clean: %s", SDL_GetError());
      close_output();
    } else if (_command.test_card) _video.screen->test_card(true);
    break;
  }
#endif
}

void AppWindow::disable_output() {
  _settings->update([](Settings &s) { s.clean_enabled = false; });
  close_output();
}

bool AppWindow::open_output() {
  if (!_video.open(_target)) return false;
  SDL_SyncWindow(_video.window);
  _dirty = true;
  _check_output_at = now_s() + 0.6;
  update_output();
  KP_LOGI("clean: %s on %s", SDL_GetCurrentVideoDriver(), SDL_GetDisplayName(_target));
  SDL_RaiseWindow(_window);
  return true;
}

void AppWindow::update_output() {
  _video.update(native(_video.window));
}

void AppWindow::close_output() {
  if (!_video.screen || (!_video.window && !_target)) return;
  _engine->stop_clean();
  _info.clean_active = false;
  _dirty = true;
  _retried_output = false;
  _video.close();
  if (_command.test_card) _video.screen->test_card(false);
  _check_output_at = 0;
  _target = 0;
  KP_LOGI("clean: output closed");
}

void AppWindow::attach() {
  if (std::exchange(_attached, true)) return;
  _path.again(now_s());
  _screen->attach(native(), _w, _h);
}

// On Wayland: nobody draws from here to the next attach(), while the window goes from one state to another
// (display/wayland_gles.h). True: somebody did.
bool AppWindow::put_aside() {
  if (!_wayland || !std::exchange(_attached, false)) return false;
  _screen->detach();
  return true;
}

// ---- its end ----

// The window goes at once. What is under way (a clip, the adapter) ends behind it, and the process ends whether that
// does or not.
void AppWindow::end() {
  if (std::exchange(_ended, true)) return;
  const auto closed = std::make_shared<std::atomic<bool>>(false);
  std::thread([closed] {
    std::this_thread::sleep_for(std::chrono::duration<double>(kEndS));
    if (*closed) return;  // (a test's process goes on)
    std::fprintf(stderr, "app: something does not end: the process does\n");
    end_process(1);
  }).detach();
  const double t0 = now_s();
  _one.going();
  if (_recorder) _recorder->stop();  // (the rules do it too, but their thread may be in a call that does not come back)
  if (_window) {
    keep_place();
    SDL_RemoveEventWatch(watch, this);
    close_output();
#if defined(_WIN32)
    SDL_HideWindow(_window);  // (first: letting go of it waits for the graphics driver)
    if (_screen) _screen->detach();
#else
    if (_screen) _screen->detach();  // (first: display/wayland_gles.h)
    SDL_HideWindow(_window);
#endif
    if (_input) SDL_PumpEvents();  // (so that it is seen to go)
  }
  _bus.reset();
  if (_session) {
    _session->stop();
    if (_session->hangs()) {  // a thread is still in a call to the adapter's driver, or the disk: what it uses stays
      for (const double end = now_s() + kClipEndS; _recorder->making() && now_s() < end;)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
      std::fprintf(stderr, "app: something does not end, after %.0f s: the process does\n", now_s() - t0);
      _settings.reset();
      end_process(1);
    }
  }
  _menu.reset();
  _session.reset();
  _engine.reset();
  _recorder.reset();
  // SDL_Quit would also destroy a window still in use by a stuck driver.
  if (!_video.close()) {
    _settings.reset();
    end_process(1);
  }
  _video.screen.reset();
  _screen.reset();
  _input.reset();
  _settings.reset();  // (written)
#if defined(__APPLE__)
  if (_metal) SDL_Metal_DestroyView(_metal);
#endif
  if (_window) SDL_DestroyWindow(_window);
  _window = nullptr;
  SDL_Quit();
  KP_LOGI("app: closed in %.1f s, after %.0f s and %d frames of the menu", now_s() - t0, t0 - _begun_t, _frames);
  *closed = true;
}

// ---- the loop ----

void AppWindow::run() {
  while (!_quit) {
    const double now = now_s(), at = next_wake(now);
    const int ms = at <= now ? 0 : std::max(1, int(std::min(std::ceil((at - now) * 1e3), 1000.)));
    SDL_Event e;
    if (ms ? SDL_WaitEventTimeout(&e, ms) : SDL_PollEvent(&e)) do
        on_event(e);
      while (SDL_PollEvent(&e));
    tick();
  }
}

double AppWindow::next_wake(double now) const {
  double at = std::min(_poll_t + kPollS, _typed.until());
  if (can_draw()) at = std::min(at, _dirty ? 0 : _host.wanted_at());
  if (const double hide = _pointer_t + kPointerS; hide > now) at = std::min(at, hide);
  if (_shots_taken < _command.shots.size()) at = std::min(at, _begun_t + _command.shots[_shots_taken].at);
  if (_command.quit_after > 0) at = std::min(at, _begun_t + _command.quit_after);
  return at;
}

// Also from inside Windows' own loop, while the title bar or an edge is held (at_once).
void AppWindow::tick() {
  if (_in_tick || _in_frame || _ended) return;
  _in_tick = true;
  const double now = now_s();
  if (auto s = _session->state(); s != _state) _state = std::move(s), _dirty = true;
  if (now >= _poll_t + kPollS) poll(now);
  if (_typed.look(now)) _dirty = true;
  if (_info.typed != _typed.text()) _info.typed = _typed.text(), _dirty = true;
  hide_pointer(now);
  hold_screen();
  while (_shots_taken < _command.shots.size() && now >= _begun_t + _command.shots[_shots_taken].at) {
    _shots.take(_command.shots[_shots_taken++].file);
    _screen->redraw();
  }
  if (_command.quit_after > 0 && now >= _begun_t + _command.quit_after) _quit = true;
  if (can_draw() && (_dirty || _host.wanted_at() <= now)) frame(now);
  if (_want_full) full_screen(*std::exchange(_want_full, std::nullopt));
  if (_look) _look({_state, _info, _frames, *_screen, _shots, _video.window ? _video.screen.get() : nullptr});
  _in_tick = false;
}

// The screen kept on, on Linux. It takes the window there: GNOME, KDE and most others have a service that is asked over
// D-Bus, but Sway and its like go by the window alone (idle-inhibit), and an X server without a desktop has a call of
// its own. SDL knows all three, and is asked on this thread only.
void AppWindow::hold_screen() {
#if defined(__linux__)
  const bool on = _hold_screen;
  if (on == SDL_ScreenSaverEnabled()) on ? SDL_DisableScreenSaver() : SDL_EnableScreenSaver();
#endif
}

void AppWindow::poll(double now) {
  _poll_t = now;
  if (!_video.pending && _video.window && _check_output_at && now >= _check_output_at) {
    _check_output_at = 0;
    SDL_Rect bounds{};
    if (!SDL_GetDisplayBounds(_target, &bounds)) {
      _target = _unique_name.empty() ? 0 : displays(_unique_name);
      if (!_target) {
        close_output();
        _refresh_monitors = true;
      }
    }
    if (_video.pending) return;
    if (_video.window && SDL_GetDisplayForWindow(_video.window) != _target && _retried_output) {
      // An inactive RandR output can still be listed. Never loop or occupy the controls' monitor.
      KP_LOGW("clean: target unavailable");
      close_output();
    } else if (_video.window && SDL_GetDisplayForWindow(_video.window) != _target) {
      _retried_output = true;
      if (!_video.close()) return;
      if (!open_output()) {
        KP_LOGW("clean: could not reopen: %s", SDL_GetError());
        close_output();
      }
    } else if (_video.window) {
      _retried_output = false;
      update_output();
    }
  }
  const WindowInfo was = _info;
  sync_output();
  _info.clean_active = _video.active();
  _info.camera_status = _engine->camera_status(_settings->get().virtual_camera);
  const Screen::Status d = _screen->status();
  _info.path = _path.look(d.path, now);
  _info.display = d.display;
  if (std::fabs(d.refresh_hz - _info.refresh_hz) > 0.05f) _info.refresh_hz = d.refresh_hz;
  _info.trouble = _screen->trouble();
  if (_folders.valid() && _folders.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
    std::tie(_info.clips_folder, _info.files_folder) = _folders.get();
  if (!(_info == was)) _dirty = true;
  if (_one.asked_to_show()) show();
  keep_place();
  std::string folder;
  {
    const std::lock_guard l(_picked->m);
    folder.swap(_picked->folder);
  }
  if (!folder.empty()) _menu->save_clips_in(folder);
  if (const uint64_t r = _settings->revision(); r != _titled) {
    _titled = r;
    _dirty = true;  // (it may be the rules that changed them)
    if (std::string t = window_title(_settings->get()); t != _title) {
      _title = std::move(t);
      SDL_SetWindowTitle(_window, _title.c_str());
    }
  }
}

void AppWindow::frame(double now) {
  if (_in_frame) return;
  _in_frame = true;
  _dirty = false;
  _frames++;
  const UiHost::Frame &f =
      _host.frame(_w, _h, _input->scale(), now, [this] { _menu->build(*_state, _info, _w, _h); });
  // (the menu's width or whether it is there may be another one now)
  _screen->set_stage(_menu->stage(_w, _h, _input->scale()));
  if (!f.changed.empty())
    _screen->set_ui(f.rgba, f.width, f.height, f.stride, f.changed.data(), int(f.changed.size()));
  _input->after_frame();
  _in_frame = false;
}

void AppWindow::wake() {
  if (_woken.exchange(true)) return;  // (one is on its way)
  SDL_Event e{};
  e.type = _wake_event;
  if (!SDL_PushEvent(&e)) _woken = false;
}

// ---- events ----

// Of the window's own changes, as they happen: Windows holds the main thread in a loop of its own while the title bar
// or an edge is held, what is posted waits until that is over, and only a watch hears of it. (Events that other threads
// push come here on those threads: none of these types is.)
// On Wayland, which has no such loop, from the queue: a watch hears of a new size while SDL has told the compositor of
// that size and not yet that it is the answer to a change of state (ack_configure), and that is no time to build the
// menu in. The states that a commit in between would be wrong for are put_aside()'s: the watch hears of those before
// the size, and window_changed() attaches again, from the queue.
void AppWindow::at_once(const SDL_Event &e) {
  if (e.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED) resized();
  if (e.type == SDL_EVENT_WINDOW_EXPOSED) {
    if (e.window.data1)
      tick();  // (SDL's timer in that loop)
    else
      _screen->redraw();
  }
}

void AppWindow::on_event(const SDL_Event &e) {
  if (e.type == _wake_event) {
    _woken = false;
    return;
  }
  if (e.type >= SDL_EVENT_DISPLAY_FIRST && e.type <= SDL_EVENT_DISPLAY_LAST) _refresh_monitors = true;
  if (_video.window && e.type == SDL_EVENT_DISPLAY_REMOVED && e.display.displayID == _target) {
    // RandR can remove and re-add the same connector during a mode change.
    KP_LOGI("clean: display removed");
    _video.pause();
    _check_output_at = now_s() + 0.6;
    return;
  }
  if (e.type >= SDL_EVENT_WINDOW_FIRST && e.type <= SDL_EVENT_WINDOW_LAST &&
      e.window.windowID != SDL_GetWindowID(_window)) {
    if (!_video.window || e.window.windowID != SDL_GetWindowID(_video.window)) return;
    if (e.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) return disable_output();
    if (e.type == SDL_EVENT_WINDOW_DISPLAY_CHANGED) _check_output_at = now_s() + 0.6;
    if (!_check_output_at) update_output();
    return;
  }
  if (_video.window && SDL_GetWindowFromEvent(&e) == _video.window) {
    if (e.type == SDL_EVENT_KEY_DOWN && !e.key.repeat) {
      if (e.key.key == SDLK_ESCAPE) return disable_output();
      if (e.key.key == SDLK_F11) {
        if (!_video.pause()) return;
        SDL_SetWindowFullscreen(_video.window, !(SDL_GetWindowFlags(_video.window) & SDL_WINDOW_FULLSCREEN));
        SDL_SyncWindow(_video.window);
        update_output();
      }
    }
    return;
  }
  if (_wayland) at_once(e);
  if (e.type == SDL_EVENT_MOUSE_MOTION) pointer_moved(e.motion.x, e.motion.y);
  const bool menus = _input->event(e);
  if (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN && e.button.button == SDL_BUTTON_LEFT) {
    const bool first = std::exchange(_on_picture, !menus);
    if (e.button.clicks == 2 && first && !menus) full_screen(!is_full());
  }
  if (menus) return;
  switch (e.type) {
    case SDL_EVENT_QUIT:
    case SDL_EVENT_WINDOW_CLOSE_REQUESTED: _quit = true; break;
    case SDL_EVENT_WINDOW_SHOWN:
    case SDL_EVENT_WINDOW_HIDDEN:
    case SDL_EVENT_WINDOW_MINIMIZED:
    case SDL_EVENT_WINDOW_MAXIMIZED:
    case SDL_EVENT_WINDOW_RESTORED:
    case SDL_EVENT_WINDOW_ENTER_FULLSCREEN:
    case SDL_EVENT_WINDOW_LEAVE_FULLSCREEN: window_changed(); break;
    case SDL_EVENT_WINDOW_DISPLAY_CHANGED: _refresh_monitors = true; _path.again(now_s()); break;
    case SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED:
      SDL_SetWindowMinimumSize(_window, int(kLeastW * unit()), int(kLeastH * unit()));
      _dirty = true;
      break;
    case SDL_EVENT_SYSTEM_THEME_CHANGED: dark_title(_window); break;  // (SDL has just made it Windows' own)
    case SDL_EVENT_MOUSE_MOTION: _menu->pointer_over_picture(); break;
    case SDL_EVENT_KEY_DOWN: on_key(e.key); break;
    default: break;
  }
}

// Those the menu has not taken (it has them all while something is typed in it)
void AppWindow::on_key(const SDL_KeyboardEvent &k) {
#if defined(__APPLE__)
  constexpr SDL_Keymod kHeld = SDL_KMOD_GUI;
#else
  constexpr SDL_Keymod kHeld = SDL_KMOD_CTRL;
#endif
  if (k.repeat) return;
  const SDL_Keymod held = k.mod & (SDL_KMOD_CTRL | SDL_KMOD_GUI | SDL_KMOD_ALT);
  if (k.key == SDLK_F11 && !held) return full_screen(!is_full());
  if (held) {
    if (held & ~kHeld) return;
    if (k.key == SDLK_Q) _quit = true;
    if (k.key == SDLK_R) _session->record();
    if (k.key >= SDLK_1 && k.key < SDLK_1 + kTabs) _menu->show_tab(Tab(k.key - SDLK_1));
    if (k.key >= SDLK_KP_1 && k.key < SDLK_KP_1 + kTabs) _menu->show_tab(Tab(k.key - SDLK_KP_1));
    _dirty = true;
    return;
  }
  _dirty = true;
  if (k.key == SDLK_ESCAPE) {
    if (_typed.give_up()) return;
    if (is_full()) return full_screen(false);
    if (!_menu->menu_open()) _menu->show_menu(true);
    return;
  }
  const char c = k.key >= SDLK_A && k.key <= SDLK_Z         ? char(k.key)
                 : k.key >= SDLK_0 && k.key <= SDLK_9       ? char(k.key)
                 : k.key >= SDLK_KP_1 && k.key <= SDLK_KP_9 ? char('1' + (k.key - SDLK_KP_1))
                                                            : '\0';
  std::optional<Channel> ch;
  if (c && _typed.typed(c, now_s(), ch)) {
    if (!ch) return;
    _settings->update([&](Settings &s) { choose_typed(s, *ch); });
    _session->tune();
  } else if (k.key == SDLK_M) {
    _menu->show_menu(!_menu->menu_open());
  } else if (k.key == SDLK_I) {
    _menu->next_info();
  }
}

// (Windows sends a move also when it is the window that has moved under it, or something over it has gone)
void AppWindow::pointer_moved(float x, float y) {
  if (x == _pointer_x && y == _pointer_y) return;
  _pointer_x = x, _pointer_y = y;
  _pointer_t = now_s();
  hide_pointer(_pointer_t);
}

// It goes away over the picture once it has been still for a while and there is no menu; not while it is on one of the
// buttons that are there for it only. On another (Record) it goes as if it had left the window, and the tooltip with it.
void AppWindow::hide_pointer(double now) {
  const bool open = _menu->menu_open();
  if (open) _pointer_t = std::max(_pointer_t, now - kPointerS + 1);  // (a second after the menu has gone, at the least)
  const bool on_button = _host.pointer_inside();
  const bool hide = !open && now >= _pointer_t + kPointerS && !(on_button && _menu->buttons_up());
  if (hide == _pointer_hidden) return;
  _pointer_hidden = hide;
  if (hide && on_button) _host.mouse_left();
  hide ? SDL_HideCursor() : SDL_ShowCursor();
}

// ---- the window's changes ----

void AppWindow::window_changed() {
  const SDL_WindowFlags f = SDL_GetWindowFlags(_window);
  _shown = !(f & (SDL_WINDOW_HIDDEN | SDL_WINDOW_MINIMIZED));
  if (_shown) attach();
  if (_video.screen) _screen->resize(_shown ? _w : 0, _shown ? _h : 0);
  const bool full = f & SDL_WINDOW_FULLSCREEN;
  if (full != _info.fullscreen) {
    _info.fullscreen = full;
    _path.again(now_s());
  }
  _dirty = true;
}

// All of it in one go: the size, the picture's part of it, and the menu's image for it
void AppWindow::resized() {
  int w = 0, h = 0;
  _input->size(w, h);
  if (w <= 0 || h <= 0 || (w == _w && h == _h)) return;
  _w = w, _h = h;
  _path.again(now_s());
  if (!_video.screen || _shown) _screen->resize(w, h);
  _screen->set_stage(_menu->stage(w, h, _input->scale()));
  _dirty = true;
  frame(now_s());
}

// Without a border over all of the monitor it is on, never with a mode of its own (SDL's way unless it is told
// otherwise); on a Mac in a space of its own.
void AppWindow::full_screen(bool on) {
  const bool aside = put_aside();
  if (!SDL_SetWindowFullscreen(_window, on)) KP_LOGW("app: full screen: %s", SDL_GetError());
  if (aside) attach();
  window_changed();
}

void AppWindow::show() {
  if (SDL_GetWindowFlags(_window) & SDL_WINDOW_MINIMIZED) SDL_RestoreWindow(_window);
  SDL_RaiseWindow(_window);
}

// Looked at now and then, and not told by events: while a window is made larger, or full screen, or small again, those
// have its new size before they say what it is of.
void AppWindow::keep_place() {
  const SDL_WindowFlags f = SDL_GetWindowFlags(_window);
  if (f & (SDL_WINDOW_HIDDEN | SDL_WINDOW_MINIMIZED)) return;
  const bool full = f & SDL_WINDOW_FULLSCREEN, large = f & SDL_WINDOW_MAXIMIZED;
  Settings now = _settings->get();
  const Settings was = now;
  now.fullscreen = full;
  if (!full) now.maximized = large;
  if (!full && !large) {
    if (!_wayland) SDL_GetWindowPosition(_window, &now.window_x, &now.window_y);  // (nobody is told there)
    SDL_GetWindowSize(_window, &now.window_w, &now.window_h);
  }
  if (now == was) return;
  _settings->update([&](Settings &s) {
    s.fullscreen = now.fullscreen, s.maximized = now.maximized;
    s.window_x = now.window_x, s.window_y = now.window_y, s.window_w = now.window_w, s.window_h = now.window_h;
  });
}

// The system's own dialog for a folder. It answers once, when it is done, on whichever thread; poll() takes it up.
void AppWindow::pick_clips_folder() {
  const std::string from = _settings->get().dvr_folder;
  SDL_ShowOpenFolderDialog(
      [](void *data, const char *const *paths, int) {
        const std::unique_ptr<std::shared_ptr<Picked>> p(static_cast<std::shared_ptr<Picked> *>(data));
        if (!paths) KP_LOGW("app: no dialog for a folder: %s", SDL_GetError());
        if (!paths || !paths[0]) return;
        const std::lock_guard l((*p)->m);
        (*p)->folder = paths[0];
      },
      new std::shared_ptr<Picked>(_picked), _window, from.empty() ? nullptr : from.c_str(), false);
}

}  // namespace

int list_displays() {
#if defined(__linux__)
  SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "wayland,x11");
#endif
  if (!SDL_Init(SDL_INIT_VIDEO)) {
    std::fprintf(stderr, "%s\n", SDL_GetError());
    return 1;
  }
  displays({});
  SDL_Quit();
  return 0;
}

std::string run_app(const Command &command, std::shared_ptr<SettingsStore> settings, SystemPorts system, OneApp &one,
                    std::function<void(const Turn &)> look) {
  AppWindow w(command, std::move(settings), std::move(system), one, std::move(look));
  std::string why = w.open();
  if (why.empty()) w.run();
  w.end();
  return why;
}

}  // namespace kp::desk
