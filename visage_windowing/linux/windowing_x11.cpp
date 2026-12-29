/* Copyright Vital Audio, LLC
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 */

#if VISAGE_LINUX
#include <vector>
#include "windowing_x11.h"

#include "cursors/cursor_file.h"
#include "embedded/cursors.h"
#include "visage_utils/thread_utils.h"

#include <cctype>
#include <cerrno>
#include <clocale>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sstream>
#include <sys/wait.h>
#include <unistd.h>
#include <X11/cursorfont.h>
#include <X11/extensions/Xrandr.h>
#include <X11/Xutil.h>
#include <xcb/present.h>
#include <xcb/xcb.h>

namespace visage {
  static std::string _clipboard_text;

  class NativeWindowLookup {
  public:
    static NativeWindowLookup& instance() {
      static NativeWindowLookup instance;
      return instance;
    }

    void addWindow(WindowX11* window) { native_window_lookup_[window->nativeHandle()] = window; }

    void removeWindow(WindowX11* window) {
      if (native_window_lookup_.count(window->nativeHandle()))
        native_window_lookup_.erase(window->nativeHandle());
    }

    bool anyWindowOpen() const {
      for (auto& window : native_window_lookup_) {
        if (window.second->isShowing())
          return true;
      }
      return false;
    }

    void closeAll() const {
      auto windows = native_window_lookup_;
      for (auto& window : windows)
        window.second->close();
    }

    WindowX11* findWindow(::Window handle) {
      auto it = native_window_lookup_.find((void*)handle);
      return it != native_window_lookup_.end() ? it->second : nullptr;
    }

    WindowX11* pluginWindow() const {
      WindowX11* active = WindowX11::lastActiveWindow();
      if (active && active->isPluginWindow())
        return active;

      for (auto& window : native_window_lookup_) {
        if (window.second->isPluginWindow())
          return window.second;
      }
      return nullptr;
    }

  private:
    NativeWindowLookup() = default;
    ~NativeWindowLookup() = default;

    std::map<void*, WindowX11*> native_window_lookup_;
  };

  class SharedMessageWindow {
  public:
    static ::Window handle() {
      static SharedMessageWindow window;
      return window.window_handle_;
    }

  private:
    SharedMessageWindow() {
      X11Connection* x11 = X11Connection::globalInstance();
      ::Display* display = x11->display();
      window_handle_ = XCreateSimpleWindow(display, x11->rootWindow(), -100, -100, 1, 1, 0, 0, 0);
      XSelectInput(display, window_handle_, StructureNotifyMask | PropertyChangeMask);
      XFlush(display);
    }

    ~SharedMessageWindow() {
      XDestroyWindow(X11Connection::globalInstance()->display(), window_handle_);
    }

    ::Window window_handle_ = 0;
  };

  std::string latin1ToUtf8(const std::string& text) {
    std::string result;
    for (unsigned char c : text) {
      if (c < 0x80)
        result += c;
      else {
        result += static_cast<char>(0xc0 | (c >> 6));
        result += static_cast<char>(0x80 | (c & 0x3f));
      }
    }
    return result;
  }

  std::string utf8ToLatin1(const std::string& text) {
    std::string result;
    for (char32_t c : String::convertToUtf32(text))
      result += c < 0x100 ? static_cast<char>(c) : '?';
    return result;
  }

  static bool waitForWindowEvent(Display* display, ::Window window, int type, XEvent& event) {
    static constexpr int kSleepWait = 5;
    static constexpr int kMaxWaitTime = 250;
    for (int i = 0; i < kMaxWaitTime / kSleepWait; ++i) {
      if (XCheckTypedWindowEvent(display, window, type, &event))
        return true;
      Thread::sleep(kSleepWait);
    }
    return false;
  }

  // FEATHERS: THE XDND TRACE (see `setDragDropTrace`). An atom's name, and the types a source offers: the three in XdndEnter, or its whole
  // XdndTypeList when bit 0 of data.l[1] says it has more.
  // FEATHERS: XFIXES, LOADED AT RUN TIME (the build links no libXfixes; a system without it keeps the container unmarked, as before).
  struct FixesSelectionNotify { // XFixesSelectionNotifyEvent of Xfixes.h, which the build does not need to have
    int type;
    unsigned long serial;
    Bool send_event;
    Display* display;
    ::Window window;
    int subtype;
    ::Window owner;
    Atom selection;
    Time timestamp;
    Time selection_timestamp;
  };
  struct FixesApi {
    Bool (*queryExtension)(Display*, int*, int*) = nullptr;
    void (*selectSelectionInput)(Display*, ::Window, Atom, unsigned long) = nullptr;
  };
  static const FixesApi& fixesApi() {
    static const FixesApi api = [] {
      FixesApi out;
      if (void* lib = dlopen("libXfixes.so.3", RTLD_LAZY | RTLD_LOCAL)) {
        out.queryExtension = reinterpret_cast<Bool (*)(Display*, int*, int*)>(dlsym(lib, "XFixesQueryExtension"));
        out.selectSelectionInput = reinterpret_cast<void (*)(Display*, ::Window, Atom, unsigned long)>(dlsym(lib, "XFixesSelectSelectionInput"));
      }
      return out;
    }();
    return api;
  }

  static std::string toHex(unsigned long value) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    do {
      out.insert(out.begin(), kHex[value & 0xf]);
      value >>= 4;
    } while (value);
    return out;
  }

  static std::string atomName(Display* display, Atom atom) {
    if (atom == None)
      return "None";
    char* name = XGetAtomName(display, atom);
    std::string out = name ? name : "?";
    if (name)
      XFree(name);
    return out;
  }

  static std::string offeredTypes(Display* display, const XClientMessageEvent& enter, Atom type_list) {
    std::string out;
    if (enter.data.l[1] & 1) {
      Atom actual_type = None;
      int actual_format = 0;
      unsigned long count = 0, bytes_after = 0;
      unsigned char* data = nullptr;
      XGetWindowProperty(display, static_cast<::Window>(enter.data.l[0]), type_list, 0, 64, False, XA_ATOM, &actual_type,
                         &actual_format, &count, &bytes_after, &data);
      if (data && actual_format == 32) {
        const Atom* atoms = reinterpret_cast<const Atom*>(data);
        for (unsigned long i = 0; i < count; ++i)
          out += (out.empty() ? "" : ",") + atomName(display, atoms[i]);
      }
      else
        out = "(XdndTypeList unreadable)";
      if (data)
        XFree(data);
      return out;
    }
    for (int i = 2; i <= 4; ++i) {
      if (enter.data.l[i] != None)
        out += (out.empty() ? "" : ",") + atomName(display, static_cast<Atom>(enter.data.l[i]));
    }
    return out;
  }

  static Atom takeWindowProperty(Display* display, ::Window window, Atom property, std::string& data) {
    Atom type = None;
    int format = 0;
    unsigned long num_items = 0, bytes_after = 0;
    unsigned char* value = nullptr;
    XGetWindowProperty(display, window, property, 0, ~0, True, AnyPropertyType, &type, &format,
                       &num_items, &bytes_after, &value);
    if (value) {
      if (format == 8)
        data.append(reinterpret_cast<char*>(value), num_items);
      XFree(value);
    }
    return type;
  }

  static bool readIncrementalProperty(Display* display, ::Window window, Atom property, Atom& type,
                                      std::string& data) {
    XEvent event;
    while (waitForWindowEvent(display, window, PropertyNotify, event)) {
      if (event.xproperty.atom != property || event.xproperty.state != PropertyNewValue)
        continue;

      std::string chunk;
      Atom chunk_type = takeWindowProperty(display, window, property, chunk);
      if (chunk_type == None)
        continue;

      type = chunk_type;
      if (chunk.empty())
        return true;
      data += chunk;
    }
    return false;
  }

  std::string readClipboardTextX11() {
    X11Connection* x11 = X11Connection::globalInstance();
    if (x11->display() == nullptr)
      return {};
    Display* display = x11->display();
    ::Window window = SharedMessageWindow::handle();

    ::Window selection_owner = XGetSelectionOwner(display, x11->clipboard());
    if (selection_owner == None)
      return "";
    if (selection_owner == window || NativeWindowLookup::instance().findWindow(selection_owner))
      return _clipboard_text;

    std::string result;
    Atom type = None;
    Atom selection_property = XInternAtom(display, "VISAGE_SELECT", False);
    XEvent stale_event;
    while (XCheckTypedWindowEvent(display, window, SelectionNotify, &stale_event))
      continue;
    XDeleteProperty(display, window, selection_property);

    for (Atom target : { x11->utf8String(), XA_STRING }) {
      XConvertSelection(display, x11->clipboard(), target, selection_property, window, CurrentTime);

      XEvent event;
      if (!waitForWindowEvent(display, window, SelectionNotify, event))
        break;
      if (event.xselection.property != selection_property)
        continue;

      type = takeWindowProperty(display, window, selection_property, result);
      if (type == x11->incr() && !readIncrementalProperty(display, window, selection_property, type, result))
        type = None;
      break;
    }

    XEvent property_event;
    while (XCheckTypedWindowEvent(display, window, PropertyNotify, &property_event))
      continue;

    if (type != x11->utf8String() && type != XA_STRING)
      return "";
    if (!result.empty() && result.back() == 0)
      result.pop_back();
    return type == XA_STRING ? latin1ToUtf8(result) : result;
  }

  void setClipboardTextX11(const std::string& text) {
    _clipboard_text = text;

    WindowX11* plugin_window = NativeWindowLookup::instance().pluginWindow();
    X11Connection* x11 = plugin_window ? plugin_window->x11Connection() : X11Connection::globalInstance();
    if (x11->display() == nullptr)
      return;

    ::Window owner = plugin_window ? (::Window)plugin_window->nativeHandle() :
                                     SharedMessageWindow::handle();
    X11Connection::DisplayLock lock(x11);
    XSetSelectionOwner(x11->display(), XA_PRIMARY, owner, CurrentTime);
    XSetSelectionOwner(x11->display(), x11->clipboard(), owner, CurrentTime);
    XSync(x11->display(), False);
  }

  void setCursorStyleX11(MouseCursor style) {
    WindowX11* window = WindowX11::lastActiveWindow();
    if (window == nullptr)
      return;

    X11Connection* x11 = window->x11Connection();
    X11Connection::DisplayLock lock(x11);

    Cursor cursor;
    switch (style) {
    case MouseCursor::Invisible: cursor = x11->cursors().no_cursor; break;
    case MouseCursor::Arrow: cursor = x11->cursors().arrow_cursor; break;
    case MouseCursor::IBeam: cursor = x11->cursors().ibeam_cursor; break;
    case MouseCursor::Crosshair: cursor = x11->cursors().crosshair_cursor; break;
    case MouseCursor::Pointing: cursor = x11->cursors().pointing_cursor; break;
    case MouseCursor::Drag: cursor = x11->cursors().drag_cursor; break;
    case MouseCursor::Dragging: cursor = x11->cursors().dragging_cursor; break;
    case MouseCursor::HorizontalResize: cursor = x11->cursors().horizontal_resize_cursor; break;
    case MouseCursor::VerticalResize: cursor = x11->cursors().vertical_resize_cursor; break;
    case MouseCursor::TopLeftResize: cursor = x11->cursors().top_left_resize_cursor; break;
    case MouseCursor::TopRightResize: cursor = x11->cursors().top_right_resize_cursor; break;
    case MouseCursor::BottomLeftResize: cursor = x11->cursors().bottom_left_resize_cursor; break;
    case MouseCursor::BottomRightResize: cursor = x11->cursors().bottom_right_resize_cursor; break;
    case MouseCursor::MultiDirectionalResize:
      cursor = x11->cursors().multi_directional_resize_cursor;
      break;
    default: return;
    }

    XDefineCursor(x11->display(), (::Window)window->nativeHandle(), cursor);
    XFlush(x11->display());
  }

  MouseCursor windowResizeCursor(int operation) {
    switch (operation) {
    case kResizeLeft | kResizeTop: return MouseCursor::TopLeftResize;
    case kResizeRight | kResizeTop: return MouseCursor::TopRightResize;
    case kResizeLeft | kResizeBottom: return MouseCursor::BottomLeftResize;
    case kResizeRight | kResizeBottom: return MouseCursor::BottomRightResize;
    case kResizeLeft:
    case kResizeRight: return MouseCursor::HorizontalResize;
    case kResizeTop:
    case kResizeBottom: return MouseCursor::VerticalResize;
    default: return MouseCursor::Arrow;
    }
  }

  void setCursorVisibleX11(bool visible) {
    if (visible)
      setCursorStyleX11(MouseCursor::Arrow);
    else
      setCursorStyleX11(MouseCursor::Invisible);
  }

  Point cursorPositionX11() {
    WindowX11* window = WindowX11::lastActiveWindow();
    if (window == nullptr)
      return { 0, 0 };

    X11Connection* x11 = X11Connection::globalInstance();
    X11Connection::DisplayLock lock(x11);
    ::Window root_return, child_return;
    int root_x = 0, root_y = 0;
    int win_x = 0, win_y = 0;
    unsigned int mask_return = 0;

    XQueryPointer(x11->display(), (::Window)window->nativeHandle(), &root_return, &child_return,
                  &root_x, &root_y, &win_x, &win_y, &mask_return);
    return window->convertToLogical(IPoint(win_x, win_y));
  }

  static void setNativeCursorPosition(IPoint native_position) {
    WindowX11* window = WindowX11::lastActiveWindow();
    if (window == nullptr)
      return;

    X11Connection* x11 = window->x11Connection();
    X11Connection::DisplayLock lock(x11);
    XWarpPointer(x11->display(), None, (::Window)window->nativeHandle(), 0, 0, 0, 0,
                 native_position.x, native_position.y);
    XFlush(x11->display());
  }

  void setCursorPositionX11(Point window_position) {
    WindowX11* window = WindowX11::lastActiveWindow();
    if (window == nullptr)
      return;

    setNativeCursorPosition(window->convertToNative(window_position));
  }

  void setCursorScreenPositionX11(Point window_position) {
    WindowX11* window = WindowX11::lastActiveWindow();
    if (window == nullptr)
      return;

    X11Connection* x11 = X11Connection::globalInstance();
    X11Connection::DisplayLock lock(x11);

    IPoint position = window->convertToNative(window_position);
    XWarpPointer(x11->display(), None, x11->rootWindow(), 0, 0, 0, 0, position.x, position.y);
    XFlush(x11->display());
  }

  static IPoint nativeCursorScreenPosition() {
    X11Connection* x11 = X11Connection::globalInstance();
    if (x11->display() == nullptr)
      return {};

    X11Connection::DisplayLock lock(x11);

    ::Window root_return, child_return;
    int root_x = 0, root_y = 0;
    int win_x = 0, win_y = 0;
    unsigned int mask_return = 0;

    XQueryPointer(x11->display(), x11->rootWindow(), &root_return, &child_return, &root_x, &root_y,
                  &win_x, &win_y, &mask_return);
    return { root_x, root_y };
  }

  static double refreshRate(XRRScreenResources* screen_resources, XRRCrtcInfo* info) {
    for (int i = 0; i < screen_resources->nmode; ++i) {
      if (screen_resources->modes[i].id == info->mode)
        return screen_resources->modes[i].dotClock * 1.0 /
               (screen_resources->modes[i].hTotal * screen_resources->modes[i].vTotal);
    }
    return MonitorInfo::kDefaultRefreshRate;
  }

  static constexpr float kInchToMm = 25.4f;
  static constexpr float kMinDpi = 50.0f;
  static constexpr float kMaxDpi = 500.0f;

  static float screenDpi(Display* display) {
    int screen = DefaultScreen(display);
    int width_mm = DisplayWidthMM(display, screen);
    if (width_mm <= 0)
      return Window::kDefaultDpi;
    return DisplayWidth(display, screen) * kInchToMm / width_mm;
  }

  static float monitorDpi(const XRRCrtcInfo* crtc, const XRROutputInfo* output, float screen_dpi) {
    bool aspect_ratio_as_size = output->mm_width == 160 &&
                                (output->mm_height == 90 || output->mm_height == 100);
    if (aspect_ratio_as_size)
      return Window::kDefaultDpi;

    float dpi = screen_dpi;
    if (output->mm_width) {
      bool rotated = crtc->rotation & (RR_Rotate_90 | RR_Rotate_270);
      dpi = (rotated ? crtc->height : crtc->width) * kInchToMm / output->mm_width;
    }
    if (dpi < kMinDpi || dpi > kMaxDpi)
      return Window::kDefaultDpi;
    return dpi;
  }

  static float resourceDpi(Display* display) {
    const char* resources = XResourceManagerString(display);
    const char* dpi_setting = resources ? std::strstr(resources, "Xft.dpi:") : nullptr;
    if (dpi_setting == nullptr)
      return 0.0f;

    float dpi = std::strtof(dpi_setting + std::strlen("Xft.dpi:"), nullptr);
    return dpi >= kMinDpi && dpi <= kMaxDpi ? dpi : 0.0f;
  }

  static float roundDpi(float dpi) {
    static constexpr float kDpiAdjustment = 4.0f / Window::kDefaultDpi;
    return std::round(dpi * kDpiAdjustment) / kDpiAdjustment;
  }

  static std::vector<MonitorInfo> monitors() {
    X11Connection* x11 = X11Connection::globalInstance();
    if (x11->display() == nullptr)
      return {};

    X11Connection::DisplayLock lock(x11);
    Display* display = x11->display();

    std::vector<MonitorInfo> result;
    float resource_dpi = resourceDpi(display);
    float screen_dpi = screenDpi(display);

    XRRScreenResources* screen_resources = XRRGetScreenResourcesCurrent(display, x11->rootWindow());
    if (screen_resources == nullptr)
      return result;

    for (int i = 0; i < screen_resources->noutput; ++i) {
      XRROutputInfo* output_info = XRRGetOutputInfo(display, screen_resources,
                                                    screen_resources->outputs[i]);
      if (output_info == nullptr)
        continue;

      XRRCrtcInfo* info = nullptr;
      if (output_info->crtc && output_info->connection == RR_Connected)
        info = XRRGetCrtcInfo(display, screen_resources, output_info->crtc);

      if (info) {
        MonitorInfo monitor_info;
        monitor_info.bounds = IBounds(info->x, info->y, info->width, info->height);
        float dpi = resource_dpi > 0.0f ? resource_dpi : monitorDpi(info, output_info, screen_dpi);
        monitor_info.dpi = roundDpi(dpi);
        monitor_info.refresh_rate = refreshRate(screen_resources, info);
        result.push_back(monitor_info);
        XRRFreeCrtcInfo(info);
      }
      XRRFreeOutputInfo(output_info);
    }

    XRRFreeScreenResources(screen_resources);
    return result;
  }

  static MonitorInfo screenMonitorInfo() {
    X11Connection* x11 = X11Connection::globalInstance();
    if (x11->display() == nullptr)
      return {};

    X11Connection::DisplayLock lock(x11);
    Display* display = x11->display();

    int screen = DefaultScreen(display);
    MonitorInfo result;
    result.bounds = IBounds(0, 0, DisplayWidth(display, screen), DisplayHeight(display, screen));
    float resource_dpi = resourceDpi(display);
    result.dpi = roundDpi(resource_dpi > 0.0f ? resource_dpi : screenDpi(display));
    return result;
  }

  const MonitorInfo& nearestMonitor(const std::vector<MonitorInfo>& monitors, IPoint point) {
    VISAGE_ASSERT(!monitors.empty());
    const MonitorInfo* nearest = &monitors.front();
    long long nearest_distance = -1;
    for (const MonitorInfo& monitor : monitors) {
      const IBounds& bounds = monitor.bounds;
      long long x_distance = std::max({ bounds.x() - point.x, 0, point.x - bounds.right() + 1 });
      long long y_distance = std::max({ bounds.y() - point.y, 0, point.y - bounds.bottom() + 1 });
      long long distance = x_distance * x_distance + y_distance * y_distance;
      if (nearest_distance < 0 || distance < nearest_distance) {
        nearest = &monitor;
        nearest_distance = distance;
      }
    }
    return *nearest;
  }

  MonitorInfo monitorForWindow(const std::vector<MonitorInfo>& monitors, const MonitorInfo& current,
                               IBounds window_bounds) {
    if (monitors.empty())
      return current;

    IPoint center = window_bounds.topLeft() +
                    IPoint(window_bounds.width() / 2, window_bounds.height() / 2);
    const MonitorInfo& target = nearestMonitor(monitors, center);
    if (target.bounds == current.bounds || target.dpi == current.dpi)
      return target;

    float scale = target.dpi / current.dpi;
    IPoint scaled_center = window_bounds.topLeft() +
                           IPoint(std::round(window_bounds.width() * scale / 2.0f),
                                  std::round(window_bounds.height() * scale / 2.0f));
    if (nearestMonitor(monitors, scaled_center).bounds == target.bounds)
      return target;
    return current;
  }

  static MonitorInfo monitorInfoForPosition(IPoint point) {
    std::vector<MonitorInfo> all_monitors = monitors();
    if (all_monitors.empty())
      return screenMonitorInfo();
    return nearestMonitor(all_monitors, point);
  }

  static MonitorInfo activeMonitorInfo() {
    return monitorInfoForPosition(nativeCursorScreenPosition());
  }

  static void setWindowName(X11Connection* x11, ::Window window, const std::string& name) {
    Atom net_wm_name = XInternAtom(x11->display(), "_NET_WM_NAME", False);
    Xutf8SetWMProperties(x11->display(), window, name.c_str(), nullptr, nullptr, 0, nullptr,
                         nullptr, nullptr);
    XChangeProperty(x11->display(), window, net_wm_name, x11->utf8String(), 8, PropModeReplace,
                    (const unsigned char*)name.c_str(), name.size());
  }

  static Bool isWindowEvent(Display* display, XEvent* event, XPointer window) {
    return event->xany.window == *reinterpret_cast<::Window*>(window);
  }

  static constexpr long kNetWmStateAdd = 1;
  static constexpr long kNetWmStateToggle = 2;

  static void sendMaximizeState(X11Connection* x11, ::Window window, long action) {
    Display* display = x11->display();
    XEvent event = {};
    event.type = ClientMessage;
    event.xclient.window = window;
    event.xclient.message_type = XInternAtom(display, "_NET_WM_STATE", False);
    event.xclient.format = 32;
    event.xclient.data.l[0] = action;
    event.xclient.data.l[1] = XInternAtom(display, "_NET_WM_STATE_MAXIMIZED_HORZ", False);
    event.xclient.data.l[2] = XInternAtom(display, "_NET_WM_STATE_MAXIMIZED_VERT", False);

    XSendEvent(display, x11->rootWindow(), False, SubstructureRedirectMask | SubstructureNotifyMask, &event);
    XFlush(display);
  }

  static bool showDesktopMessageBox(const std::string& title, const std::string& message) {
    std::string title_arg = "--title=" + title;
    std::string text_arg = "--text=" + message;
    char zenity[] = "zenity";
    char info[] = "--info";
    char no_markup[] = "--no-markup";
    char* args[] = { zenity, info, no_markup, title_arg.data(), text_arg.data(), nullptr };

    posix_spawn_file_actions_t file_actions;
    posix_spawn_file_actions_init(&file_actions);
    posix_spawn_file_actions_addopen(&file_actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&file_actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    pid_t pid = 0;
    int result = posix_spawnp(&pid, zenity, &file_actions, nullptr, args, environ);
    posix_spawn_file_actions_destroy(&file_actions);
    if (result != 0)
      return false;

    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
      if (errno != EINTR)
        return true;
    }
    return WIFEXITED(status) && WEXITSTATUS(status) <= 1;
  }

  class X11MessageBox {
  public:
    static constexpr int kFontSize = 14;
    static constexpr int kTitleFontSize = 16;
    static constexpr int kPadding = 24;
    static constexpr int kSpacing = 12;
    static constexpr int kMinTextWidth = 280;
    static constexpr int kMaxTextWidth = 420;
    static constexpr int kMinButtonWidth = 96;
    static constexpr int kButtonHeight = 34;
    static constexpr int kButtonPadding = 24;

    X11MessageBox(X11Connection* x11, std::string title, const std::string& message) :
        x11_(x11), display_(x11->display()), title_(std::move(title)) {
      if (std::strcmp(setlocale(LC_CTYPE, nullptr), "C") == 0)
        setlocale(LC_CTYPE, "");

      MonitorInfo monitor = activeMonitorInfo();
      scale_ = std::max(1.0f, monitor.dpi / Window::kDefaultDpi);
      title_font_ = createFontSet("bold", scaled(kTitleFontSize));
      text_font_ = createFontSet("medium", scaled(kFontSize));
      if (title_font_ == nullptr || text_font_ == nullptr)
        return;

      title_lines_ = wrapText(title_font_, title_, scaled(kMaxTextWidth));
      lines_ = wrapText(text_font_, message, scaled(kMaxTextWidth));
      layout(monitor.bounds);
      createWindow();
    }

    ~X11MessageBox() {
      if (window_) {
        XFreeGC(display_, gc_);
        XDestroyWindow(display_, window_);
        XFlush(display_);
      }
      if (title_font_)
        XFreeFontSet(display_, title_font_);
      if (text_font_)
        XFreeFontSet(display_, text_font_);
    }

    void run() {
      if (window_ == 0)
        return;

      static constexpr int kSleepWait = 10;
      Atom wm_delete_window = XInternAtom(display_, "WM_DELETE_WINDOW", False);
      XEvent event;
      while (true) {
        if (!XCheckIfEvent(display_, &event, isWindowEvent, reinterpret_cast<XPointer>(&window_))) {
          Thread::sleep(kSleepWait);
          continue;
        }

        if (event.type == Expose && event.xexpose.count == 0)
          draw();
        else if (event.type == MotionNotify)
          setHovered(button_.contains(event.xmotion.x, event.xmotion.y));
        else if (event.type == LeaveNotify)
          setHovered(false);
        else if (event.type == ButtonPress && event.xbutton.button == Button1) {
          pressed_ = button_.contains(event.xbutton.x, event.xbutton.y);
          draw();
        }
        else if (event.type == ButtonRelease && event.xbutton.button == Button1) {
          bool clicked = pressed_ && button_.contains(event.xbutton.x, event.xbutton.y);
          pressed_ = false;
          if (clicked)
            return;
          draw();
        }
        else if (event.type == KeyPress) {
          KeySym keysym = XLookupKeysym(&event.xkey, 0);
          if (keysym == XK_Return || keysym == XK_KP_Enter || keysym == XK_Escape || keysym == XK_space)
            return;
        }
        else if (event.type == ClientMessage && static_cast<Atom>(event.xclient.data.l[0]) == wm_delete_window)
          return;
        else if (event.type == DestroyNotify)
          return;
      }
    }

  private:
    int scaled(int value) const { return std::round(value * scale_); }

    XFontSet createFontSet(const std::string& weight, int pixel_size) {
      std::string size = std::to_string(pixel_size);
      std::string pattern = "-*-helvetica-" + weight + "-r-normal--" + size + "-*-*-*-p-*-*-*," +
                            "-*-*-" + weight + "-r-normal--" + size + "-*-*-*-p-*-*-*," + "-*-*-" +
                            weight + "-r-normal--" + size + "-*-*-*-*-*-*-*," +
                            "-*-*-*-r-normal--" + size + "-*-*-*-*-*-*-*,fixed";
      char** missing = nullptr;
      int num_missing = 0;
      char* default_string = nullptr;
      XFontSet font_set = XCreateFontSet(display_, pattern.c_str(), &missing, &num_missing, &default_string);
      if (missing)
        XFreeStringList(missing);
      return font_set;
    }

    int textWidth(XFontSet font, const std::string& text) const {
      return Xutf8TextEscapement(font, text.c_str(), text.size());
    }

    static int lineHeight(XFontSet font) {
      XFontSetExtents* extents = XExtentsOfFontSet(font);
      return extents->max_logical_extent.height;
    }

    static int ascent(XFontSet font) {
      XFontSetExtents* extents = XExtentsOfFontSet(font);
      return -extents->max_logical_extent.y;
    }

    std::vector<std::string> wrapText(XFontSet font, const std::string& text, int max_width) const {
      std::vector<std::string> lines;
      std::stringstream paragraphs(text);
      std::string paragraph;
      while (std::getline(paragraphs, paragraph)) {
        std::string line;
        size_t position = 0;
        while (position <= paragraph.size()) {
          size_t end = paragraph.find(' ', position);
          if (end == std::string::npos)
            end = paragraph.size();
          std::string word = paragraph.substr(position, end - position);
          std::string candidate = line.empty() ? word : line + " " + word;
          if (!line.empty() && textWidth(font, candidate) > max_width) {
            lines.push_back(line);
            line = word;
          }
          else
            line = candidate;
          position = end + 1;
        }
        lines.push_back(line);
      }
      return lines;
    }

    void layout(const IBounds& monitor_bounds) {
      int padding = scaled(kPadding);
      int content_width = 0;
      for (const std::string& line : title_lines_)
        content_width = std::max(content_width, textWidth(title_font_, line));
      for (const std::string& line : lines_)
        content_width = std::max(content_width, textWidth(text_font_, line));

      int button_width = std::max(scaled(kMinButtonWidth),
                                  textWidth(text_font_, kButtonText) + 2 * scaled(kButtonPadding));
      int button_height = scaled(kButtonHeight);
      content_width = std::max(content_width, std::max(button_width, scaled(kMinTextWidth)));

      int title_height = title_lines_.size() * lineHeight(title_font_);
      int text_height = lines_.size() * lineHeight(text_font_);
      width_ = content_width + 2 * padding;
      height_ = padding + title_height + scaled(kSpacing) + text_height + padding + button_height + padding;
      button_ = { width_ - padding - button_width, height_ - padding - button_height, button_width,
                  button_height };

      x_ = monitor_bounds.x() + (monitor_bounds.width() - width_) / 2;
      y_ = monitor_bounds.y() + (monitor_bounds.height() - height_) / 2;
    }

    unsigned long color(unsigned int rgb) {
      XColor color = {};
      color.red = ((rgb >> 16) & 0xff) * 0x101;
      color.green = ((rgb >> 8) & 0xff) * 0x101;
      color.blue = (rgb & 0xff) * 0x101;
      color.flags = DoRed | DoGreen | DoBlue;
      Colormap colormap = DefaultColormap(display_, DefaultScreen(display_));
      if (!XAllocColor(display_, colormap, &color))
        return (rgb & 0xffffff) > 0x808080 ? WhitePixel(display_, DefaultScreen(display_)) :
                                             BlackPixel(display_, DefaultScreen(display_));
      return color.pixel;
    }

    void createWindow() {
      background_ = color(kBackgroundColor);
      text_color_ = color(kTextColor);
      button_color_ = color(kButtonColor);
      button_hover_color_ = color(kButtonHoverColor);
      button_pressed_color_ = color(kButtonPressedColor);
      button_text_color_ = color(kButtonTextColor);

      XSetWindowAttributes attributes = {};
      attributes.background_pixel = background_;
      attributes.event_mask = ExposureMask | ButtonPressMask | ButtonReleaseMask | PointerMotionMask |
                              LeaveWindowMask | KeyPressMask | StructureNotifyMask;
      window_ = XCreateWindow(display_, x11_->rootWindow(), x_, y_, width_, height_, 0, CopyFromParent,
                              InputOutput, CopyFromParent, CWBackPixel | CWEventMask, &attributes);
      setWindowName(x11_, window_, title_);

      Atom window_type = XInternAtom(display_, "_NET_WM_WINDOW_TYPE", False);
      Atom dialog_type = XInternAtom(display_, "_NET_WM_WINDOW_TYPE_DIALOG", False);
      XChangeProperty(display_, window_, window_type, XA_ATOM, 32, PropModeReplace,
                      reinterpret_cast<unsigned char*>(&dialog_type), 1);
      Atom wm_state = XInternAtom(display_, "_NET_WM_STATE", False);
      Atom wm_state_above = XInternAtom(display_, "_NET_WM_STATE_ABOVE", False);
      XChangeProperty(display_, window_, wm_state, XA_ATOM, 32, PropModeReplace,
                      reinterpret_cast<unsigned char*>(&wm_state_above), 1);

      XSizeHints* size_hints = XAllocSizeHints();
      size_hints->flags = PMinSize | PMaxSize | PPosition | PSize | PWinGravity;
      size_hints->min_width = size_hints->max_width = width_;
      size_hints->min_height = size_hints->max_height = height_;
      size_hints->x = x_;
      size_hints->y = y_;
      size_hints->win_gravity = CenterGravity;
      XSetWMNormalHints(display_, window_, size_hints);
      XFree(size_hints);

      XWMHints* wm_hints = XAllocWMHints();
      wm_hints->flags = InputHint;
      wm_hints->input = True;
      XSetWMHints(display_, window_, wm_hints);
      XFree(wm_hints);

      Atom wm_delete_window = XInternAtom(display_, "WM_DELETE_WINDOW", False);
      XSetWMProtocols(display_, window_, &wm_delete_window, 1);

      gc_ = XCreateGC(display_, window_, 0, nullptr);
      XMapRaised(display_, window_);
      XFlush(display_);
    }

    void setHovered(bool hovered) {
      if (hovered_ == hovered)
        return;
      hovered_ = hovered;
      draw();
    }

    void drawText(XFontSet font, const std::vector<std::string>& lines, int y) {
      int line_height = lineHeight(font);
      for (const std::string& line : lines) {
        Xutf8DrawString(display_, window_, font, gc_, scaled(kPadding), y + ascent(font),
                        line.c_str(), line.size());
        y += line_height;
      }
    }

    void draw() {
      XSetForeground(display_, gc_, background_);
      XFillRectangle(display_, window_, gc_, 0, 0, width_, height_);

      int y = scaled(kPadding);
      XSetForeground(display_, gc_, text_color_);
      drawText(title_font_, title_lines_, y);
      y += title_lines_.size() * lineHeight(title_font_) + scaled(kSpacing);
      drawText(text_font_, lines_, y);

      unsigned long fill = pressed_ ? button_pressed_color_ :
                                      (hovered_ ? button_hover_color_ : button_color_);
      XSetForeground(display_, gc_, fill);
      XFillRectangle(display_, window_, gc_, button_.x(), button_.y(), button_.width(), button_.height());

      XSetForeground(display_, gc_, button_text_color_);
      int text_x = button_.x() + (button_.width() - textWidth(text_font_, kButtonText)) / 2;
      int text_y = button_.y() + (button_.height() - lineHeight(text_font_)) / 2 + ascent(text_font_);
      Xutf8DrawString(display_, window_, text_font_, gc_, text_x, text_y, kButtonText,
                      std::strlen(kButtonText));
      XFlush(display_);
    }

    static constexpr const char* kButtonText = "OK";
    static constexpr unsigned int kBackgroundColor = 0xfafafa;
    static constexpr unsigned int kTextColor = 0x242424;
    static constexpr unsigned int kButtonColor = 0x3584e4;
    static constexpr unsigned int kButtonHoverColor = 0x4a90e8;
    static constexpr unsigned int kButtonPressedColor = 0x1c71d8;
    static constexpr unsigned int kButtonTextColor = 0xffffff;

    X11Connection* x11_ = nullptr;
    Display* display_ = nullptr;
    std::string title_;
    float scale_ = 1.0f;
    XFontSet title_font_ = nullptr;
    XFontSet text_font_ = nullptr;
    std::vector<std::string> title_lines_;
    std::vector<std::string> lines_;
    int x_ = 0;
    int y_ = 0;
    int width_ = 0;
    int height_ = 0;
    IBounds button_;
    ::Window window_ = 0;
    GC gc_ = nullptr;
    unsigned long background_ = 0;
    unsigned long text_color_ = 0;
    unsigned long button_color_ = 0;
    unsigned long button_hover_color_ = 0;
    unsigned long button_pressed_color_ = 0;
    unsigned long button_text_color_ = 0;
    bool hovered_ = false;
    bool pressed_ = false;
  };

  void showMessageBoxX11(std::string title, std::string message) {
    if (showDesktopMessageBox(title, message))
      return;

    X11Connection* x11 = X11Connection::globalInstance();
    if (x11->display() == nullptr)
      return;

    X11MessageBox message_box(x11, std::move(title), message);
    message_box.run();
  }

  float defaultDpiScaleX11() {
    MonitorInfo monitor_info = activeMonitorInfo();
    return monitor_info.dpi / Window::kDefaultDpi;
  }

  IBounds computeWindowBoundsX11(const Dimension& x, const Dimension& y, const Dimension& width,
                                 const Dimension& height) {
    MonitorInfo monitor_info = activeMonitorInfo();
    int monitor_width = monitor_info.bounds.width();
    int monitor_height = monitor_info.bounds.height();
    float dpi_scale = monitor_info.dpi / Window::kDefaultDpi;
    int result_w = width.computeInt(dpi_scale, monitor_width, monitor_height, 100);
    int result_h = height.computeInt(dpi_scale, monitor_width, monitor_height, 100);

    int result_x = x.computeInt(monitor_info.dpi / Window::kDefaultDpi, monitor_info.bounds.width(),
                                monitor_info.bounds.height(), (monitor_width - result_w) / 2);
    int result_y = y.computeInt(monitor_info.dpi / Window::kDefaultDpi, monitor_info.bounds.width(),
                                monitor_info.bounds.height(), (monitor_height - result_h) / 2);
    return { monitor_info.bounds.x() + result_x, monitor_info.bounds.y() + result_y, result_w, result_h };
  }

  std::unique_ptr<Window> createWindowX11(const Dimension& x, const Dimension& y, const Dimension& width,
                                          const Dimension& height, Window::Decoration decoration) {
    if (X11Connection::globalInstance()->display() == nullptr)
      return nullptr;

    IBounds bounds = computeWindowBoundsX11({}, {}, width, height);
    MonitorInfo monitor_info = activeMonitorInfo();
    int window_x = x.computeInt(monitor_info.dpi / Window::kDefaultDpi, monitor_info.bounds.width(),
                                monitor_info.bounds.height(), bounds.x());
    int window_y = y.computeInt(monitor_info.dpi / Window::kDefaultDpi, monitor_info.bounds.width(),
                                monitor_info.bounds.height(), bounds.y());
    return std::make_unique<WindowX11>(window_x, window_y, bounds.width(), bounds.height(), decoration);
  }

  void closeApplicationX11() {
    NativeWindowLookup::instance().closeAll();
  }

  std::unique_ptr<Window> createPluginWindowX11(const Dimension& width, const Dimension& height,
                                                void* parent_handle) {
    if (X11Connection::globalInstance()->display() == nullptr)
      return nullptr;

    IBounds bounds = computeWindowBoundsX11({}, {}, width, height);
    auto window = std::make_unique<WindowX11>(bounds.width(), bounds.height(), parent_handle);
    if (window->x11Connection()->display() == nullptr)
      return nullptr;
    return window;
  }

  struct XcursorImage {
    unsigned int version;
    unsigned int size;
    unsigned int width;
    unsigned int height;
    unsigned int xhot;
    unsigned int yhot;
    unsigned int delay;
    unsigned int* pixels;
  };

  static Cursor embeddedCursor(void* xcursor, Display* display, const EmbeddedFile& file) {
    using ImageCreateFunction = XcursorImage* (*)(int, int);
    using ImageDestroyFunction = void (*)(XcursorImage*);
    using ImageLoadCursorFunction = Cursor (*)(Display*, const XcursorImage*);
    using DefaultSizeFunction = int (*)(Display*);

    auto default_size = reinterpret_cast<DefaultSizeFunction>(dlsym(xcursor,
                                                                    "XcursorGetDefaultSize"));
    auto image_create = reinterpret_cast<ImageCreateFunction>(dlsym(xcursor, "XcursorImageCreate"));
    auto image_destroy = reinterpret_cast<ImageDestroyFunction>(dlsym(xcursor,
                                                                      "XcursorImageDestroy"));
    auto image_load_cursor =
        reinterpret_cast<ImageLoadCursorFunction>(dlsym(xcursor, "XcursorImageLoadCursor"));
    cursor_file::Entry entry;
    int target_size = default_size ? default_size(display) : 0;
    if (!image_create || !image_destroy || !image_load_cursor ||
        !cursor_file::bestEntry(file.data, file.size, target_size, entry)) {
      return 0;
    }

    std::vector<uint32_t> pixels = cursor_file::decode(entry);
    if (pixels.empty())
      return 0;

    XcursorImage* image = image_create(entry.width, entry.height);
    if (image == nullptr)
      return 0;

    for (size_t i = 0; i < pixels.size(); ++i) {
      uint32_t alpha = pixels[i] >> 24;
      uint32_t red = ((pixels[i] >> 16) & 0xff) * alpha / 255;
      uint32_t green = ((pixels[i] >> 8) & 0xff) * alpha / 255;
      uint32_t blue = (pixels[i] & 0xff) * alpha / 255;
      image->pixels[i] = (alpha << 24) | (red << 16) | (green << 8) | blue;
    }
    image->xhot = entry.hot_x;
    image->yhot = entry.hot_y;
    Cursor cursor = image_load_cursor(display, image);
    image_destroy(image);
    return cursor;
  }

  static Cursor handCursor(Display* display, const char* theme_name, const EmbeddedFile& file,
                           unsigned int fallback_shape) {
    using LoadCursorFunction = Cursor (*)(Display*, const char*);

    Cursor cursor = 0;
    if (void* xcursor = dlopen("libXcursor.so.1", RTLD_LAZY | RTLD_LOCAL)) {
      if (auto load_cursor =
              reinterpret_cast<LoadCursorFunction>(dlsym(xcursor, "XcursorLibraryLoadCursor")))
        cursor = load_cursor(display, theme_name);
      if (cursor == 0)
        cursor = embeddedCursor(xcursor, display, file);
      dlclose(xcursor);
    }
    return cursor ? cursor : XCreateFontCursor(display, fallback_shape);
  }

  X11Connection::Cursors::Cursors(Display* display) {
    if (display == nullptr)
      return;

    XLockDisplay(display);
    Pixmap blank;
    XColor dummy;
    char data[1] = { 0 };
    blank = XCreateBitmapFromData(display, DefaultRootWindow(display), data, 1, 1);
    no_cursor = XCreatePixmapCursor(display, blank, blank, &dummy, &dummy, 0, 0);
    XFreePixmap(display, blank);

    arrow_cursor = XCreateFontCursor(display, XC_left_ptr);
    ibeam_cursor = XCreateFontCursor(display, XC_xterm);
    crosshair_cursor = XCreateFontCursor(display, XC_crosshair);
    pointing_cursor = XCreateFontCursor(display, XC_hand2);
    drag_cursor = handCursor(display, "grab", cursors::hand_grab_cur, XC_hand1);
    dragging_cursor = handCursor(display, "grabbing", cursors::hand_grabbing_cur, XC_fleur);
    horizontal_resize_cursor = XCreateFontCursor(display, XC_sb_h_double_arrow);
    vertical_resize_cursor = XCreateFontCursor(display, XC_sb_v_double_arrow);
    top_left_resize_cursor = XCreateFontCursor(display, XC_top_left_corner);
    top_right_resize_cursor = XCreateFontCursor(display, XC_top_right_corner);
    bottom_left_resize_cursor = XCreateFontCursor(display, XC_bottom_left_corner);
    bottom_right_resize_cursor = XCreateFontCursor(display, XC_bottom_right_corner);
    multi_directional_resize_cursor = XCreateFontCursor(display, XC_fleur);
    XUnlockDisplay(display);
  }

  int displayFpsX11() {
    WindowX11* window = WindowX11::lastActiveWindow();
    if (window)
      return std::round(window->monitorInfo().refresh_rate);
    return MonitorInfo::kDefaultRefreshRate;
  }

  void WindowX11::createWindow(IBounds bounds) {
    VISAGE_ASSERT(bounds.width() && bounds.height());

    ::Display* display = x11_->display();
    int screen = DefaultScreen(display);

    XSetWindowAttributes window_attributes;
    window_attributes.background_pixmap = None;
    window_attributes.border_pixel = BlackPixel(display, screen);
    window_attributes.backing_store = WhenMapped;
    window_attributes.bit_gravity = NorthWestGravity;
    window_attributes.win_gravity = NorthWestGravity;

    unsigned long attribute_mask = CWBackPixmap | CWBorderPixel | CWBackingStore | CWBitGravity |
                                   CWWinGravity;
    window_handle_ = XCreateWindow(display, x11_->rootWindow(), bounds.x(), bounds.y(),
                                   bounds.width(), bounds.height(), 0, CopyFromParent, InputOutput,
                                   CopyFromParent, attribute_mask, &window_attributes);
    setWindowName(x11_, window_handle_, VISAGE_APPLICATION_NAME);

    std::string class_name = VISAGE_APPLICATION_NAME;
    XClassHint class_hint = { class_name.data(), class_name.data() };
    XSetClassHint(display, window_handle_, &class_hint);

    unsigned char blank = 0;
    XChangeProperty(display, window_handle_, x11_->dndActionList(), XA_ATOM, 32, PropModeReplace,
                    x11_->dndActions(), X11Connection::kNumDndActions);
    XChangeProperty(display, window_handle_, x11_->dndActionDescription(), XA_STRING, 8,
                    PropModeReplace, &blank, 0);
    XChangeProperty(display, window_handle_, x11_->dndAware(), XA_ATOM, 32, PropModeReplace,
                    x11_->dndVersion(), 1);

    if (x11_->inputMethod()) {
      input_context_ = XCreateIC(x11_->inputMethod(), XNInputStyle,
                                 XIMPreeditNothing | XIMStatusNothing, XNClientWindow,
                                 window_handle_, XNFocusWindow, window_handle_, nullptr);
    }
  }

  struct ErrorHandler {
    int windows = 0;
    bool installed = false;
    XErrorHandler previous = nullptr;
  };

  static ErrorHandler& errorHandler() {
    static ErrorHandler handler;
    return handler;
  }

  static void acquireErrorHandler() {
    ErrorHandler& handler = errorHandler();
    if (handler.windows++)
      return;

    XErrorHandler previous = XSetErrorHandler(nullptr);
    XErrorHandler default_handler = XSetErrorHandler(previous);
    handler.installed = previous == default_handler;
    if (handler.installed) {
      handler.previous = previous;
      XSetErrorHandler(X11Connection::xErrorHandler);
    }
  }

  static void releaseErrorHandler() {
    ErrorHandler& handler = errorHandler();
    if (--handler.windows || !handler.installed)
      return;

    handler.installed = false;
    XErrorHandler current = XSetErrorHandler(handler.previous);
    if (current != X11Connection::xErrorHandler)
      XSetErrorHandler(current);
  }

  static long long refreshMicroseconds(const MonitorInfo& monitor_info) {
    double refresh_rate = monitor_info.refresh_rate > 0 ? monitor_info.refresh_rate :
                                                          MonitorInfo::kDefaultRefreshRate;
    return std::llround(1000000.0 / refresh_rate);
  }

  static void threadTimerCallback(WindowX11* window) {
    static constexpr int kReconnectMs = 100;
    static constexpr long long kStalledPresentUs = 100000;

    xcb_connection_t* connection = xcb_connect(nullptr, nullptr);
    while (xcb_connection_has_error(connection) && window->timerThreadRunning()) {
      xcb_disconnect(connection);
      Thread::sleep(kReconnectMs);
      connection = xcb_connect(nullptr, nullptr);
    }
    if (xcb_connection_has_error(connection)) {
      xcb_disconnect(connection);
      return;
    }

    xcb_window_t window_handle = (xcb_window_t)(uintptr_t)window->nativeHandle();
    const char* atom_name = "VISAGE_TIMER_EVENT";
    xcb_intern_atom_reply_t* atom_reply = xcb_intern_atom_reply(connection,
                                                                xcb_intern_atom(connection, False,
                                                                                std::strlen(atom_name),
                                                                                atom_name),
                                                                nullptr);
    xcb_atom_t timer_event = atom_reply ? atom_reply->atom : XCB_NONE;
    free(atom_reply);

    const xcb_query_extension_reply_t* present = xcb_get_extension_data(connection, &xcb_present_id);
    bool has_present = present && present->present;
    if (has_present)
      xcb_present_select_input(connection, xcb_generate_id(connection), window_handle,
                               XCB_PRESENT_EVENT_MASK_COMPLETE_NOTIFY);
    xcb_flush(connection);

    bool completion_driven = false;
    long long next_tick_us = time::microseconds();
    pollfd fd = { xcb_get_file_descriptor(connection), POLLIN, 0 };
    while (window->timerThreadRunning()) {
      long long period_us = window->timerMicroseconds();
      long long now_us = time::microseconds();
      int outstanding = window->presentsOutstanding();
      long long deadline_us = completion_driven && outstanding ?
                                  window->lastPresentMicroseconds() + kStalledPresentUs :
                                  next_tick_us;
      int timeout_ms = std::max(0LL, (deadline_us - now_us + 999) / 1000);
      poll(&fd, 1, std::min(timeout_ms, kReconnectMs));

      bool tick = false;
      while (xcb_generic_event_t* event = xcb_poll_for_event(connection)) {
        auto* complete = reinterpret_cast<xcb_present_complete_notify_event_t*>(event);
        if ((event->response_type & 0x7f) == XCB_GE_GENERIC && has_present &&
            complete->extension == present->major_opcode &&
            complete->event_type == XCB_PRESENT_EVENT_COMPLETE_NOTIFY &&
            complete->kind == XCB_PRESENT_COMPLETE_KIND_PIXMAP && complete->window == window_handle) {
          window->presentCompleted();
          completion_driven = true;
          tick = window->presentsOutstanding() == 0;
        }
        free(event);
      }
      if (xcb_connection_has_error(connection))
        break;

      now_us = time::microseconds();
      outstanding = window->presentsOutstanding();
      if (completion_driven && outstanding &&
          now_us >= window->lastPresentMicroseconds() + kStalledPresentUs) {
        completion_driven = false;
        window->resetPresents();
        outstanding = 0;
      }
      if (!tick && (!completion_driven || outstanding == 0) && now_us >= next_tick_us)
        tick = true;
      if (!tick)
        continue;

      if (completion_driven)
        next_tick_us = now_us + period_us;
      else
        next_tick_us = std::max(next_tick_us + period_us, now_us);
      if (!window->requestTick())
        continue;

      xcb_client_message_event_t message {};
      message.response_type = XCB_CLIENT_MESSAGE;
      message.format = 32;
      message.window = window_handle;
      message.type = timer_event;
      xcb_send_event(connection, False, window_handle, XCB_EVENT_MASK_NO_EVENT,
                     reinterpret_cast<const char*>(&message));
      xcb_flush(connection);
    }

    xcb_disconnect(connection);
  }

  WindowX11* WindowX11::last_active_window_ = nullptr;

  WindowX11::WindowX11(int x, int y, int width, int height, Decoration decoration) :
      Window(width, height), decoration_(decoration) {
    if (std::strcmp(setlocale(LC_CTYPE, nullptr), "C") == 0)
      setlocale(LC_CTYPE, "");
    acquireErrorHandler();
    x11_ = X11Connection::globalInstance();

    monitor_info_ = monitorInfoForPosition({ x + width / 2, y + height / 2 });
    X11Connection::DisplayLock lock(x11_);
    ::Display* display = x11_->display();
    IBounds bounds(x, y, width, height);
    createWindow(bounds);

    if (decoration == Decoration::Popup) {
      XSetWindowAttributes attributes;
      attributes.override_redirect = True;
      XChangeWindowAttributes(display, window_handle_, CWOverrideRedirect, &attributes);
    }
    else if (decoration == Decoration::Client)
      removeWindowDecorationButtons();

    XSizeHints* size_hints = XAllocSizeHints();
    size_hints->flags = USPosition | PMinSize;
    size_hints->x = x;
    size_hints->y = y;
    size_hints->min_width = kMinWidth;
    size_hints->min_height = kMinHeight;
    XSetWMNormalHints(display, window_handle_, size_hints);
    XFree(size_hints);

    XSelectInput(display, window_handle_, kEventMask);
    timer_microseconds_ = refreshMicroseconds(monitor_info_);
    timer_thread_running_ = true;
    timer_thread_ = std::make_unique<std::thread>(threadTimerCallback, this);
    start_draw_microseconds_ = time::microseconds();
    setDpiScale(monitor_info_.dpi / kDefaultDpi);
    XFlush(display);
    NativeWindowLookup::instance().addWindow(this);
  }

  // FEATHERS: A KEY TYPED OVER AN EMBEDDED EDITOR REACHES THE HOST AS THE REAL KEY, not as a copy this window sends on. A key goes to
  // the deepest window under the pointer that selected key events, so while this window selected them a host never heard the real
  // key, and a host that does not act on a sent copy (Bitwig, for Caps Lock and the keys after it) was left in the wrong state. At
  // rest the window selects no key events. The few keys the editor acts on at rest are grabbed instead, passively and ASYNCHRONOUSLY
  // (nothing is ever frozen waiting for this thread): a grabbed key comes to this window as before, whatever else is going on, and
  // every other key is left to the server, which gives it to the host itself. A grab that is not wanted costs the host that key
  // over the editor, so the list is the keys the editor has a use for and no more.
  static bool keyGrabDisabledByEnvironment() {
    const char* value = std::getenv("FEATHERS_X11_KEY_GRAB");
    return value != nullptr && value[0] == '0';
  }

  // The chords of the editor at rest, each given the lock-key variants a grab must name: Caps Lock and Mod2, which is Num Lock on the
  // usual map. A grab names its modifiers exactly, so with Scroll Lock on, or Num Lock on another modifier, these keys are not
  // grabbed and go to the host, which is the safe side. The chords: Escape, Delete and Backspace alone; Ctrl with Z, Y, A, C, X, V, D, G (undo, redo, select all, copy, cut, paste, duplicate, group),
  // alone and with Shift; Ctrl with = + - 0 and the keypad's + - 0 (the UI scale), alone and with Shift.
  static void grabEditorKeys(Display* display, ::Window window) {
    struct Chord {
      KeySym key;
      unsigned int modifiers;
    };
    static constexpr KeySym kControlKeys[] = { XK_z, XK_y, XK_a, XK_c, XK_x, XK_v, XK_d, XK_g, XK_equal, XK_plus, XK_minus,
                                               XK_0, XK_KP_Add, XK_KP_Subtract, XK_KP_0 };
    std::vector<Chord> chords = { { XK_Escape, 0 }, { XK_Delete, 0 }, { XK_BackSpace, 0 } };
    for (KeySym key : kControlKeys) {
      chords.push_back({ key, ControlMask });
      chords.push_back({ key, ControlMask | ShiftMask });
    }
    static constexpr unsigned int kLockVariants[] = { 0, LockMask, Mod2Mask, LockMask | Mod2Mask };

    for (const Chord& chord : chords) {
      const int keycode = XKeysymToKeycode(display, chord.key);
      if (keycode == 0)
        continue;
      for (unsigned int lock : kLockVariants)
        XGrabKey(display, keycode, chord.modifiers | lock, window, False, GrabModeAsync, GrabModeAsync);
    }
    XFlush(display);
  }

  WindowX11::WindowX11(int width, int height, void* parent_handle) : Window(width, height) {
    static constexpr long kEmbedVersion = 0;
    static constexpr long kEmbedMapped = 1;

    acquireErrorHandler();
    plugin_x11_ = std::make_unique<X11Connection>();
    x11_ = plugin_x11_.get();
    if (x11_->display() == nullptr)
      return;

    monitor_info_ = activeMonitorInfo();
    X11Connection::DisplayLock lock(x11_);
    ::Display* display = x11_->display();

    parent_handle_ = (::Window)parent_handle;
    XSelectInput(display, parent_handle_, StructureNotifyMask);

    createWindow({ 0, 0, width, height });
    Atom atom_embed_info = XInternAtom(display, "_XEMBED_INFO", False);
    long embed_info[2] = { kEmbedVersion, kEmbedMapped };

    XChangeProperty(display, window_handle_, atom_embed_info, atom_embed_info, 32, PropModeReplace,
                    reinterpret_cast<unsigned char*>(embed_info), 2);

    // FEATHERS: THE HOST'S CONTAINER IS NOT MARKED. XdndAware and XdndProxy on a window another client made told every source that
    // looks at toplevels (and the host's own drag code) to send there: a source that ignores the proxy then waits on that window's
    // creator, which never answers, and the host's in-app drags were sent to a window that is not the host's to answer for. A drop
    // reaches this window through its OWN XdndAware (createWindow) and an XdndProxy naming itself, for a source that descends to it.
    XChangeProperty(display, window_handle_, x11_->dndProxy(), XA_WINDOW, 32, PropModeReplace,
                    (unsigned char*)&window_handle_, 1);
    XReparentWindow(display, window_handle_, parent_handle_, 0, 0);

    key_grab_ = !keyGrabDisabledByEnvironment();
    if (key_grab_)
      grabEditorKeys(display, window_handle_);
    XSelectInput(display, window_handle_, key_grab_ ? (kEventMask & ~(KeyPressMask | KeyReleaseMask)) : kEventMask);
    // FEATHERS: THE CATCHER'S KILL SWITCH, read once for this window.
    catcher_enabled_ = !catcherDisabledByEnvironment();
    // FEATHERS: TOLD WHEN A DRAG BEGINS OR ENDS (the XdndSelection owner), to mark the host's container for a foreign drag only.
    {
      const FixesApi& fixes = fixesApi();
      int event_base = 0, error_base = 0;
      if (!xfixesDisabledForTest() && fixes.queryExtension && fixes.selectSelectionInput && fixes.queryExtension(display, &event_base, &error_base)) {
        fixes_event_base_ = event_base;
        // XFixesSetSelectionOwnerNotifyMask | SelectionWindowDestroyNotifyMask | SelectionClientCloseNotifyMask: a drag ends when its owner
        // gives the selection up, or its window or its client goes, and the last two say nothing through the first.
        fixes.selectSelectionInput(display, window_handle_, x11_->dndSelection(), (1L << 0) | (1L << 1) | (1L << 2));
      }
    }
    XFlush(display);

    timer_microseconds_ = refreshMicroseconds(monitor_info_);
    timer_thread_running_ = true;
    timer_thread_ = std::make_unique<std::thread>(threadTimerCallback, this);
    start_draw_microseconds_ = time::microseconds();
    setDpiScale(monitor_info_.dpi / kDefaultDpi);
    NativeWindowLookup::instance().addWindow(this);
  }

  // FEATHERS: errors from a container the host has already destroyed are expected while moving out of it, and must not reach the
  // default handler (which exits).
  static int ignoreReparentError(Display*, XErrorEvent*) {
    return 0;
  }

  // FEATHERS: THE EMBEDDED WINDOW MOVES, AND WHAT IT KNOWS OF ITS CONTAINER MOVES WITH IT. Events are dispatched by `parent_handle_`
  // (processPluginFdEvents), and an XDND source addresses the container, so a window moved by a bare XReparentWindow kept filtering
  // by the container it was BUILT into: after a reopen into a new one, every drag message was dropped unseen and no XdndStatus was
  // ever sent, so a source waiting for one held the pointer. Here the old container's marks go (only while they still name this
  // window), StructureNotify follows (its size is the one followed), and no container is marked: drops reach this window by its own
  // XdndAware and its XdndProxy naming itself. A null parent moves the window out to the root, unmapped.
  // FEATHERS: THE TOPLEVEL THE EDITOR SITS IN: the root's child above this window (the host's toplevel, or its frame). 0 when detached.
  ::Window WindowX11::hostToplevel() const {
    ::Display* display = x11_->display();
    ::Window at = window_handle_;
    for (int depth = 0; depth < 32 && at != 0; ++depth) {
      ::Window root = 0, parent = 0;
      ::Window* kids = nullptr;
      unsigned int n = 0;
      if (XQueryTree(display, at, &root, &parent, &kids, &n) == 0)
        return 0;
      if (kids)
        XFree(kids);
      if (parent == root)
        return at == window_handle_ ? 0 : at;
      at = parent;
    }
    return 0;
  }

  // FEATHERS: TRACE ONLY: where the pointer is and what is under it, as a source that looks would find it: the root x,y; the deepest window
  // under the pointer (descending XQueryPointer's child from the root), whether it is XdndAware and whether it carries WM_STATE; and how
  // long ago this window (or its container) last had a ConfigureNotify.
  std::string WindowX11::pointerContext() const {
    ::Display* display = x11_->display();
    ::Window root = 0, child = 0;
    int rootX = 0, rootY = 0, x = 0, y = 0;
    unsigned int mask = 0;
    ::Window at = x11_->rootWindow();
    ::Window deepest = at;
    XErrorHandler previous = XSetErrorHandler(&ignoreReparentError);
    if (XQueryPointer(display, at, &root, &child, &rootX, &rootY, &x, &y, &mask)) {
      for (int depth = 0; depth < 32 && child != 0; ++depth) {
        deepest = child;
        at = child;
        child = 0;
        if (!XQueryPointer(display, at, &root, &child, &rootX, &rootY, &x, &y, &mask))
          break;
      }
    }
    const auto has = [&](Atom property) {
      Atom type = None;
      int format = 0;
      unsigned long n = 0, after = 0;
      unsigned char* data = nullptr;
      const bool yes = XGetWindowProperty(display, deepest, property, 0, 1, False, AnyPropertyType, &type, &format, &n, &after, &data) == Success && data && n > 0;
      if (data)
        XFree(data);
      return yes;
    };
    const bool aware = has(x11_->dndAware());
    const bool wmState = has(XInternAtom(display, "WM_STATE", False));
    XSync(display, False);
    XSetErrorHandler(previous);
    const long long age = last_configure_ == std::chrono::steady_clock::time_point {}
                              ? -1
                              : std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - last_configure_).count();
    return "pointer " + std::to_string(rootX) + "," + std::to_string(rootY) + " deepest 0x" + toHex(deepest) + " aware=" + (aware ? "yes" : "no") +
           " wm_state=" + (wmState ? "yes" : "no") + " configure_age=" + (age < 0 ? std::string("none") : std::to_string(age) + "ms");
  }

  void WindowX11::hideCatcher(const char* why) {
    if (catcher_ == 0 || !catcher_mapped_)
      return;
    XUnmapWindow(x11_->display(), catcher_);
    XFlush(x11_->display());
    catcher_mapped_ = false;
    catcher_spent_ = true; // a drag's catcher maps once: an unmapped one stays down until the next owner change
    if (dragDropTraced()) {
      std::string line = std::string("xdnd catcher unmapped: ") + why;
      if (!catcher_entered_) {
        const long long mapped = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - catcher_since_).count();
        line = "xdnd catcher unmapped with no Enter after " + std::to_string(mapped) + " ms: " + why + "; " + pointerContext();
      }
      traceDragDrop(line.c_str());
    }
  }

  void WindowX11::destroyCatcher(const char* why) {
    if (catcher_ == 0 || x11_ == nullptr || x11_->display() == nullptr)
      return;
    XErrorHandler previous = XSetErrorHandler(&ignoreReparentError);
    XDestroyWindow(x11_->display(), catcher_);
    XSync(x11_->display(), False);
    XSetErrorHandler(previous);
    if (dragDropTraced()) {
      std::string line = "xdnd catcher 0x" + toHex(catcher_) + " destroyed: " + why;
      traceDragDrop(line.c_str());
    }
    catcher_ = 0;
    catcher_mapped_ = false;
  }

  // FEATHERS: THE XDND CATCHER. A host that drags from its own window to a plugin it embeds may look only at the WM_STATE client window under
  // the pointer, check XdndAware there, and send there directly, ignoring any proxy and never descending: that window is the host's, so its
  // messages never reach this connection, and an unanswered source holds the pointer. So, only while the host's own drag is over this
  // editor, a window of OURS stands in that place: an InputOnly, override-redirect child of the root over the editor's rect, XdndAware 5 and
  // WM_STATE, selecting no pointer or key events. It is mapped only while ALL of these hold, re-decided on every pump: (i) the drag is the
  // host's own (the owner gate's known-ancestor decision); (ii) a pointer button is held; (iii) the topmost window under the pointer is the
  // host's toplevel (or the catcher), and the pointer is over the editor. It goes the moment any fails, at Leave, after a Drop is answered,
  // and after a hard timeout; it is raised only when mapped, and destroyed at a detach and with the window.
  void WindowX11::updateCatcher() {
    ::Display* display = x11_->display();
    if (display == nullptr || window_handle_ == 0)
      return;
    const auto now = std::chrono::steady_clock::now();
    const char* fails = nullptr;
    ::Window root = 0, top = 0;
    int rootX = 0, rootY = 0, x = 0, y = 0;
    unsigned int mask = 0;
    XWindowAttributes ours {};
    if (!catcher_enabled_)
      return; // the kill switch: no catcher window, ever
    if (parent_handle_ == 0)
      fails = "detached";
    else if (!own_drag_)
      fails = "not the host's own drag";
    else if (!XQueryPointer(display, x11_->rootWindow(), &root, &top, &rootX, &rootY, &x, &y, &mask) ||
             (mask & (Button1Mask | Button2Mask | Button3Mask | Button4Mask | Button5Mask)) == 0)
      fails = "no button held";
    else if (top != hostToplevel() && !(catcher_ != 0 && top == catcher_))
      fails = "another window is topmost under the pointer";
    else if (!XGetWindowAttributes(display, window_handle_, &ours) || ours.map_state != IsViewable)
      fails = "the editor is not on screen";
    else if (catcher_mapped_ && now - catcher_since_ > std::chrono::duration<double>(catcherTimeoutSeconds()))
      fails = "timeout";
    int left = 0, topY = 0;

    ::Window child = 0;
    if (fails == nullptr) {
      XTranslateCoordinates(display, window_handle_, x11_->rootWindow(), 0, 0, &left, &topY, &child);
      if (rootX < left || rootY < topY || rootX >= left + ours.width || rootY >= topY + ours.height)
        fails = "the pointer is not over the editor";
    }
    if (fails != nullptr) {
      hideCatcher(fails);
      return;
    }
    if (catcher_mapped_ || catcher_spent_)
      return;
    if (catcher_ == 0) {
      XSetWindowAttributes attributes {};
      attributes.override_redirect = True;
      attributes.event_mask = NoEventMask;
      catcher_ = XCreateWindow(display, x11_->rootWindow(), left, topY, ours.width, ours.height, 0, 0, InputOnly, CopyFromParent,
                               CWOverrideRedirect | CWEventMask, &attributes);
      noteCatcherCreated();
      XChangeProperty(display, catcher_, x11_->dndAware(), XA_ATOM, 32, PropModeReplace, x11_->dndVersion(), 1);
      const Atom wmState = XInternAtom(display, "WM_STATE", False);
      const long state[2] = { 1, 0 };
      XChangeProperty(display, catcher_, wmState, wmState, 32, PropModeReplace, reinterpret_cast<const unsigned char*>(state), 2);
    }


    // THE BOOKKEEPING FIRST, then the map: an Enter that comes before this map's line (or before the map itself) is kept, since
    // catcher_entered_ is the drag's (reset at its owner change), not the map's.
    catcher_mapped_ = true;
    catcher_since_ = now;
    XMoveResizeWindow(display, catcher_, left, topY, ours.width, ours.height);
    XMapRaised(display, catcher_);
    XFlush(display);
    if (dragDropTraced()) {
      std::string line = "xdnd catcher 0x" + toHex(catcher_) + " mapped over the editor at " + std::to_string(left) + "," + std::to_string(topY) + " " +
                         std::to_string(ours.width) + "x" + std::to_string(ours.height) + " (the host's own drag, a button held, its toplevel topmost); " + pointerContext();
      traceDragDrop(line.c_str());
    }
  }

  // FEATHERS: MARK OR UNMARK THE CONTAINER (XdndAware, and an XdndProxy naming this window); an unmark touches only marks that name us.
  void WindowX11::setContainerMarks(bool on) {
    container_marked_ = on;
    ::Display* display = x11_->display();
    if (display == nullptr || parent_handle_ == 0 || window_handle_ == 0)
      return;
    XSync(display, False);
    XErrorHandler previous = XSetErrorHandler(&ignoreReparentError);
    if (on) {
      // A CONTAINER THE HOST MARKED ITSELF (its own XdndAware, a proxy to a window of its own) is the host's: left as it is. Marked only when
      // it carries no XdndAware, or a proxy that already names this window.
      Atom type = None;
      int format = 0;
      unsigned long n = 0, after = 0;
      unsigned char* data = nullptr;
      const bool aware = XGetWindowProperty(display, parent_handle_, x11_->dndAware(), 0, 1, False, XA_ATOM, &type, &format, &n, &after, &data) ==
                             Success && data != nullptr && n == 1;
      if (data)
        XFree(data);


      const ::Window proxy = dragDropProxy(parent_handle_);
      if (!aware || proxy == window_handle_) {
        XChangeProperty(display, parent_handle_, x11_->dndAware(), XA_ATOM, 32, PropModeReplace, x11_->dndVersion(), 1);
        XChangeProperty(display, parent_handle_, x11_->dndProxy(), XA_WINDOW, 32, PropModeReplace, (unsigned char*)&window_handle_, 1);
      }
      else {
        container_marked_ = false; // not ours to mark or to clear
        if (dragDropTraced()) {
          std::string line = "xdnd host container 0x" + toHex(parent_handle_) + " carries its own marks (proxy 0x" + toHex(proxy) + "): left as they are";
          traceDragDrop(line.c_str());
        }
      }
    }
    else if (dragDropProxy(parent_handle_) == window_handle_) {
      XDeleteProperty(display, parent_handle_, x11_->dndAware());
      XDeleteProperty(display, parent_handle_, x11_->dndProxy());
    }
    XSync(display, False);
    XSetErrorHandler(previous);
  }

  // FEATHERS: THE PROCESS BEHIND A WINDOW'S CLIENT: a window of the same client (the same id with the resource mask cleared) that carries
  // _NET_WM_PID. The window manager's _NET_CLIENT_LIST on the root is read first (one round trip); only without it, the tree is walked,
  // hard-bounded. The mask is the server's, the same for every client, so this connection's own serves: Xlib keeps it as resource_mask,
  // reached through the opaque _XPrivDisplay (private4; Xlibint.h orders resource_base, resource_mask, resource_id). `client` is set to the window whose pid was read. 0 for none.
  int WindowX11::pidOfClient(::Window window, ::Window* client) const {
    ::Display* display = x11_->display();
    if (client)
      *client = 0;
    if (display == nullptr || window == 0)
      return 0;
    const unsigned long mask = static_cast<unsigned long>(((_XPrivDisplay)display)->private4); // Xlib's resource_mask (private3 is resource_base, private5 resource_id)
    const unsigned long base = window & ~mask;
    const Atom netWmPid = XInternAtom(display, "_NET_WM_PID", False);
    const Atom clientList = XInternAtom(display, "_NET_CLIENT_LIST", False);
    const auto pidOn = [&](::Window w) -> int {
      Atom type = None;
      int format = 0;
      unsigned long n = 0, after = 0;
      unsigned char* data = nullptr;
      int pid = 0;
      if (XGetWindowProperty(display, w, netWmPid, 0, 1, False, XA_CARDINAL, &type, &format, &n, &after, &data) == Success && data && n == 1)
        pid = static_cast<int>(*reinterpret_cast<const unsigned long*>(data));
      if (data)
        XFree(data);
      return pid;
    };
    std::vector<::Window> candidates;
    bool listed = false;
    {
      Atom type = None;
      int format = 0;
      unsigned long n = 0, after = 0;
      unsigned char* data = nullptr;
      if (XGetWindowProperty(display, x11_->rootWindow(), clientList, 0, 4096, False, XA_WINDOW, &type, &format, &n, &after, &data) == Success &&
          data && format == 32) {
        listed = true;
        const ::Window* ids = reinterpret_cast<const ::Window*>(data);
        for (unsigned long k = 0; k < n; ++k) {
          if ((ids[k] & ~mask) == base)
            candidates.push_back(ids[k]);
        }
      }
      if (data)
        XFree(data);
    }
    XErrorHandler previous = XSetErrorHandler(&ignoreReparentError);
    int found = 0;
    ::Window from = 0;
    if ((found = pidOn(window)) != 0)
      from = window;
    for (size_t k = 0; found == 0 && k < candidates.size(); ++k) {
      if ((found = pidOn(candidates[k])) != 0)
        from = candidates[k];
    }
    if (found == 0 && !listed) { // no window manager list: the tree, at most 512 windows
      std::vector<::Window> frontier { x11_->rootWindow() };
      int visited = 0;
      for (int depth = 0; depth < 6 && found == 0 && !frontier.empty() && visited < 512; ++depth) {
        std::vector<::Window> next;
        for (::Window w : frontier) {
          ::Window root = 0, parent = 0;
          ::Window* kids = nullptr;
          unsigned int count = 0;
          if (XQueryTree(display, w, &root, &parent, &kids, &count) == 0)
            continue;
          for (unsigned int i = 0; i < count && found == 0 && visited < 512; ++i, ++visited) {
            if ((kids[i] & ~mask) == base && (found = pidOn(kids[i])) != 0)
              from = kids[i];
            next.push_back(kids[i]);
          }
          if (kids)
            XFree(kids);
        }
        frontier.swap(next);
      }
    }
    XSync(display, False);
    XSetErrorHandler(previous);
    if (client)
      *client = from;
    return found;
  }

  // FEATHERS: A DRAG BEGAN OR ENDED (the XdndSelection owner changed). The host's container is marked as a drop target only for a FOREIGN
  // source: one whose process is not this one nor one of its ancestors (a host's main process sits above its plugin host). A host's own
  // in-app drag must never find a mark on its window: its source sends there, and the window's creator (the host) never answers itself.
  // An UNKNOWN pid leaves it unmarked: a mark is made only for a pid known AND known not to be ours or an ancestor's, so an owner
  // nothing can identify fails safe (a missed drop, never a jam). No owner (the drag ended) unmarks: the default is unmarked, so a host's own drag never races a
  // mark; a foreign drag is marked from its owner change on (a source that looks before this is pumped finds no mark: the race).
  //
  // THE PID NAMESPACE CAVEAT (not handled): _NET_WM_PID is what the owner's client wrote, a pid in ITS namespace, while the walk reads ours
  // (/proc). In a sandbox (a flatpak host) the host's own processes share our namespace, so its own drags compare right; a foreign source
  // outside the sandbox writes a host pid, which can collide with a small sandbox ancestor's pid (1, 2, ...) and read as "own", leaving the
  // container unmarked for it (the safe side: no jam, only a missed drop). Comparing only when the owner's namespace is ours would need the
  // owner's /proc/<pid>/ns/pid, which a sandbox cannot see for an outside pid; it is not attempted.
  void WindowX11::handleDragOwner(::Window owner) {
    bool mark = false;
    std::string why;
    if (owner == None) {
      why = "no drag (owner None)";
      own_drag_ = false;
    }
    else {
      ::Window client = 0;
      const int pid = pidOfClient(owner, &client);
      const bool own = pid > 0 && pidIsSelfOrAncestor(pid, static_cast<int>(getpid()), [](int p) { return parentPidFromProc(p); });
      mark = pid > 0 && !own;
      own_drag_ = own;
      catcher_spent_ = false; // a new drag: its catcher may map
      catcher_entered_ = false; // and has had no Enter yet
      why = pid <= 0 ? "unknown pid: left unmarked" : own ? "this process or an ancestor (the host's own drag)" : "a foreign process";
      why = "owner 0x" + toHex(owner) + " client window 0x" + toHex(client) + " pid " + (pid > 0 ? std::to_string(pid) : std::string("unknown")) + ": " + why;
    }
    setContainerMarks(mark);
    if (dragDropTraced()) {
      std::string line = "xdnd drag owner " + why + (mark ? ": host container marked" : ": host container unmarked");
      if (own_drag_)
        line += "; " + pointerContext();
      traceDragDrop(line.c_str());
    }
  }

  void WindowX11::reparent(void* parent_handle) {
    X11Connection::DisplayLock lock(x11_);
    ::Display* display = x11_->display();
    if (display == nullptr || window_handle_ == 0)
      return;
    XSync(display, False);
    XErrorHandler previous = XSetErrorHandler(&ignoreReparentError);
    const ::Window next = (::Window)parent_handle;
    if (parent_handle_ && parent_handle_ != next) {
      if (dragDropProxy(parent_handle_) == window_handle_) {
        XDeleteProperty(display, parent_handle_, x11_->dndAware());
        XDeleteProperty(display, parent_handle_, x11_->dndProxy());
      }
      XSelectInput(display, parent_handle_, NoEventMask);
    }
    if (next) {
      XSelectInput(display, next, StructureNotifyMask);
      // FEATHERS: the new container is not marked (see the constructor); a mark an older build left naming this window is cleared.
      if (dragDropProxy(next) == window_handle_) {
        XDeleteProperty(display, next, x11_->dndAware());
        XDeleteProperty(display, next, x11_->dndProxy());
      }
      XChangeProperty(display, window_handle_, x11_->dndProxy(), XA_WINDOW, 32, PropModeReplace,
                      (unsigned char*)&window_handle_, 1);
      XReparentWindow(display, window_handle_, next, 0, 0);
      XMapWindow(display, window_handle_);
    }
    else {
      XUnmapWindow(display, window_handle_);
      XReparentWindow(display, window_handle_, x11_->rootWindow(), 0, 0);
      container_marked_ = false; // detached: whatever drag marked the last container, the next container starts unmarked
      destroyCatcher("detached"); // a kept window nobody pumps never has a catcher
    }
    parent_handle_ = next;
    XSync(display, False);
    XSetErrorHandler(previous);
    if (next && container_marked_)
      setContainerMarks(true); // a foreign drag under way: its new container is marked too
  }

  WindowX11::~WindowX11() {
    destroyCatcher("window destroyed");
    NativeWindowLookup::instance().removeWindow(this);
    if (last_active_window_ == this)
      last_active_window_ = nullptr;

    timer_thread_running_ = false;
    if (timer_thread_ && timer_thread_->joinable())
      timer_thread_->join();

    timer_thread_.reset();

    X11Connection::DisplayLock lock(x11_);
    WindowX11* next_owner = isPluginWindow() ? NativeWindowLookup::instance().pluginWindow() : nullptr;
    if (next_owner && x11_->display()) {
      X11Connection* next_x11 = next_owner->x11Connection();
      X11Connection::DisplayLock next_lock(next_x11);
      for (Atom selection : { (Atom)XA_PRIMARY, x11_->clipboard() }) {
        if (XGetSelectionOwner(x11_->display(), selection) == window_handle_)
          XSetSelectionOwner(next_x11->display(), selection, (::Window)next_owner->nativeHandle(),
                             CurrentTime);
      }
      XSync(next_x11->display(), False);
    }

    if (parent_handle_ && dragDropProxy(parent_handle_) == window_handle_) {
      XDeleteProperty(x11_->display(), parent_handle_, x11_->dndAware());
      XDeleteProperty(x11_->display(), parent_handle_, x11_->dndProxy());
    }
    if (input_context_)
      XDestroyIC(input_context_);
    if (window_handle_)
      XDestroyWindow(x11_->display(), window_handle_);

    if (x11_->display())
      XSync(x11_->display(), False);
    releaseErrorHandler();
  }

  void WindowX11::framePresented() {
    last_present_us_ = time::microseconds();
    presents_outstanding_++;
  }

  double WindowX11::drawTime() const {
    return (time::microseconds() - start_draw_microseconds_) / 1000000.0;
  }

  int WindowX11::resizeOperationForPosition(int x, int y) const {
    if (decoration_ != Decoration::Client)
      return 0;

    int border = kClientResizeBorder * dpiScale();
    int operation = 0;
    if (x <= border)
      operation = kResizeLeft;
    else if (x >= clientWidth() - border)
      operation = kResizeRight;
    if (y <= border)
      operation |= kResizeTop;
    else if (y >= clientHeight() - border)
      operation |= kResizeBottom;

    return operation;
  }

  void WindowX11::removeWindowDecorationButtons() {
    Atom mwm_hints = XInternAtom(x11_->display(), "_MOTIF_WM_HINTS", False);
    struct MwmHints {
      unsigned long flags = 0;
      unsigned long functions = 0;
      unsigned long decorations = 0;
      long input_mode = 0;
      unsigned long status = 0;
    };

    MwmHints hints;
    hints.flags = 2;
    XChangeProperty(x11_->display(), window_handle_, mwm_hints, mwm_hints, 32, PropModeReplace,
                    reinterpret_cast<unsigned char*>(&hints), 5);
  }

  void* WindowX11::initWindow() const {
    return (void*)SharedMessageWindow::handle();
  }

  template<typename F>
  void WindowX11::editSizeHints(F&& edit) {
    if (parent_handle_)
      return;

    X11Connection::DisplayLock lock(x11_);
    XSizeHints* size_hints = XAllocSizeHints();
    long supplied_return;
    XGetWMNormalHints(x11_->display(), window_handle_, size_hints, &supplied_return);
    edit(*size_hints);
    XSetWMNormalHints(x11_->display(), window_handle_, size_hints);
    XFree(size_hints);
  }

  void WindowX11::setFixedAspectRatio(bool fixed) {
    Window::setFixedAspectRatio(fixed);
    editSizeHints([this, fixed](XSizeHints& size_hints) {
      size_hints.flags = fixed ? (size_hints.flags | PAspect) : (size_hints.flags & ~PAspect);
      size_hints.min_aspect.x = clientWidth();
      size_hints.min_aspect.y = clientHeight();
      size_hints.max_aspect.x = clientWidth();
      size_hints.max_aspect.y = clientHeight();
    });
  }

  IPoint WindowX11::retrieveWindowDimensions() {
    X11Connection::DisplayLock lock(x11_);
    XWindowAttributes attributes;
    if (XGetWindowAttributes(x11_->display(), window_handle_, &attributes) == 0)
      return { clientWidth(), clientHeight() };

    return { attributes.width, attributes.height };
  }

  void WindowX11::updateMonitor(int width, int height) {
    if (parent_handle_)
      return;

    IPoint position;
    ::Window child;
    if (!XTranslateCoordinates(x11_->display(), window_handle_, x11_->rootWindow(), 0, 0,
                               &position.x, &position.y, &child)) {
      return;
    }

    IBounds window_bounds(position.x, position.y, width, height);
    if (window_bounds == last_window_bounds_)
      return;

    last_window_bounds_ = window_bounds;
    IPoint center = position + IPoint(width / 2, height / 2);
    if (monitor_info_.bounds.contains(center))
      return;

    MonitorInfo monitor_info = monitorForWindow(monitors(), monitor_info_, window_bounds);
    bool dpi_changed = monitor_info.dpi != monitor_info_.dpi;
    monitor_info_ = monitor_info;
    if (!dpi_changed)
      return;

    float scale = monitor_info_.dpi / kDefaultDpi;
    int scaled_width = std::round(width * scale / dpiScale());
    int scaled_height = std::round(height * scale / dpiScale());
    setDpiScale(scale);
    setMinimumSizeHints();
    handleAdjustResize(&scaled_width, &scaled_height, true, true);
    setNativeWindowSize(scaled_width, scaled_height);
  }

  void WindowX11::setMinimumSizeHints() {
    int min_width = kMinWidth;
    int min_height = kMinHeight;
    handleAdjustResize(&min_width, &min_height, true, true);
    editSizeHints([min_width, min_height](XSizeHints& size_hints) {
      size_hints.flags |= PMinSize;
      size_hints.min_width = min_width;
      size_hints.min_height = min_height;
    });
  }

  void WindowX11::passEventToParent(XEvent& event) {
    if (parent_handle_ == 0)
      return;

    X11Connection::DisplayLock lock(x11_);

    ::Window root = 0, parent = 0;
    ::Window* children = nullptr;
    unsigned int num_children = 0;
    Display* display = x11_->display();

    if (XQueryTree(display, window_handle_, &root, &parent, &children, &num_children) == 0)
      return;

    if (children)
      XFree(children);

    event.xany.window = parent;
    XSendEvent(display, parent, False, NoEventMask, &event);
    XFlush(display);
  }

  static int mouseButtonState(unsigned int state) {
    int result = 0;
    if (state & Button1Mask)
      result = result | kMouseButtonLeft;
    if (state & Button2Mask)
      result = result | kMouseButtonMiddle;
    if (state & Button3Mask)
      result = result | kMouseButtonRight;
    return result;
  }

  static int modifierStateFromMask(unsigned int state) {
    int result = 0;
    if (state & ShiftMask)
      result = result | kModifierShift;
    if (state & ControlMask)
      result = result | kModifierRegCtrl;
    if (state & Mod1Mask)
      result = result | kModifierAlt;
    if (state & Mod4Mask)
      result = result | kModifierMeta;
    return result;
  }

  int WindowX11::modifierState() const {
    // Feathers (re-port of fork 9d168ca): the live modifier mask from XQueryPointer, on this
    // window's own connection.
    if (x11_ == nullptr || x11_->display() == nullptr || window_handle_ == 0)
      return 0;
    X11Connection::DisplayLock lock(x11_);
    ::Window root_return, child_return;
    int root_x = 0, root_y = 0, win_x = 0, win_y = 0;
    unsigned int mask_return = 0;
    if (!XQueryPointer(x11_->display(), window_handle_, &root_return, &child_return, &root_x,
                       &root_y, &win_x, &win_y, &mask_return))
      return 0;
    return modifierStateFromMask(mask_return);
  }

  static MouseButton buttonFromEvent(XEvent& event) {
    if (event.xbutton.button == Button1)
      return kMouseButtonLeft;
    if (event.xbutton.button == Button2)
      return kMouseButtonMiddle;
    if (event.xbutton.button == Button3)
      return kMouseButtonRight;
    return kMouseButtonNone;
  }

  KeyCode translateKeyCode(KeySym keysym) {
    switch (keysym) {
    case XK_a: return KeyCode::A;
    case XK_b: return KeyCode::B;
    case XK_c: return KeyCode::C;
    case XK_d: return KeyCode::D;
    case XK_e: return KeyCode::E;
    case XK_f: return KeyCode::F;
    case XK_g: return KeyCode::G;
    case XK_h: return KeyCode::H;
    case XK_i: return KeyCode::I;
    case XK_j: return KeyCode::J;
    case XK_k: return KeyCode::K;
    case XK_l: return KeyCode::L;
    case XK_m: return KeyCode::M;
    case XK_n: return KeyCode::N;
    case XK_o: return KeyCode::O;
    case XK_p: return KeyCode::P;
    case XK_q: return KeyCode::Q;
    case XK_r: return KeyCode::R;
    case XK_s: return KeyCode::S;
    case XK_t: return KeyCode::T;
    case XK_u: return KeyCode::U;
    case XK_v: return KeyCode::V;
    case XK_w: return KeyCode::W;
    case XK_x: return KeyCode::X;
    case XK_y: return KeyCode::Y;
    case XK_z: return KeyCode::Z;
    case XK_A: return KeyCode::A;
    case XK_B: return KeyCode::B;
    case XK_C: return KeyCode::C;
    case XK_D: return KeyCode::D;
    case XK_E: return KeyCode::E;
    case XK_F: return KeyCode::F;
    case XK_G: return KeyCode::G;
    case XK_H: return KeyCode::H;
    case XK_I: return KeyCode::I;
    case XK_J: return KeyCode::J;
    case XK_K: return KeyCode::K;
    case XK_L: return KeyCode::L;
    case XK_M: return KeyCode::M;
    case XK_N: return KeyCode::N;
    case XK_O: return KeyCode::O;
    case XK_P: return KeyCode::P;
    case XK_Q: return KeyCode::Q;
    case XK_R: return KeyCode::R;
    case XK_S: return KeyCode::S;
    case XK_T: return KeyCode::T;
    case XK_U: return KeyCode::U;
    case XK_V: return KeyCode::V;
    case XK_W: return KeyCode::W;
    case XK_X: return KeyCode::X;
    case XK_Y: return KeyCode::Y;
    case XK_Z: return KeyCode::Z;
    case XK_1: return KeyCode::Number1;
    case XK_2: return KeyCode::Number2;
    case XK_3: return KeyCode::Number3;
    case XK_4: return KeyCode::Number4;
    case XK_5: return KeyCode::Number5;
    case XK_6: return KeyCode::Number6;
    case XK_7: return KeyCode::Number7;
    case XK_8: return KeyCode::Number8;
    case XK_9: return KeyCode::Number9;
    case XK_0: return KeyCode::Number0;
    case XK_Return: return KeyCode::Return;
    case XK_Escape: return KeyCode::Escape;
    case XK_BackSpace: return KeyCode::Backspace;
    case XK_Tab: return KeyCode::Tab;
    case XK_space: return KeyCode::Space;
    case XK_minus: return KeyCode::Minus;
    case XK_equal: return KeyCode::Equals;
    case XK_bracketleft: return KeyCode::LeftBracket;
    case XK_bracketright: return KeyCode::RightBracket;
    case XK_backslash: return KeyCode::Backslash;
    case XK_semicolon: return KeyCode::Semicolon;
    case XK_apostrophe: return KeyCode::Apostrophe;
    case XK_grave: return KeyCode::Grave;
    case XK_comma: return KeyCode::Comma;
    case XK_period: return KeyCode::Period;
    case XK_slash: return KeyCode::Slash;
    case XK_Caps_Lock: return KeyCode::CapsLock;
    case XK_F1: return KeyCode::F1;
    case XK_F2: return KeyCode::F2;
    case XK_F3: return KeyCode::F3;
    case XK_F4: return KeyCode::F4;
    case XK_F5: return KeyCode::F5;
    case XK_F6: return KeyCode::F6;
    case XK_F7: return KeyCode::F7;
    case XK_F8: return KeyCode::F8;
    case XK_F9: return KeyCode::F9;
    case XK_F10: return KeyCode::F10;
    case XK_F11: return KeyCode::F11;
    case XK_F12: return KeyCode::F12;
    case XK_Print: return KeyCode::PrintScreen;
    case XK_Scroll_Lock: return KeyCode::ScrollLock;
    case XK_Pause: return KeyCode::Pause;
    case XK_Insert: return KeyCode::Insert;
    case XK_Home: return KeyCode::Home;
    case XK_Page_Up: return KeyCode::PageUp;
    case XK_Delete: return KeyCode::Delete;
    case XK_End: return KeyCode::End;
    case XK_Page_Down: return KeyCode::PageDown;
    case XK_Right: return KeyCode::Right;
    case XK_Left: return KeyCode::Left;
    case XK_Down: return KeyCode::Down;
    case XK_Up: return KeyCode::Up;
    case XK_Num_Lock: return KeyCode::NumLock;
    case XK_KP_Divide: return KeyCode::KPDivide;
    case XK_KP_Multiply: return KeyCode::KPMultiply;
    case XK_KP_Subtract: return KeyCode::KPMinus;
    case XK_KP_Add: return KeyCode::KPPlus;
    case XK_KP_Enter: return KeyCode::KPEnter;
    case XK_KP_1: return KeyCode::KP1;
    case XK_KP_2: return KeyCode::KP2;
    case XK_KP_3: return KeyCode::KP3;
    case XK_KP_4: return KeyCode::KP4;
    case XK_KP_5: return KeyCode::KP5;
    case XK_KP_6: return KeyCode::KP6;
    case XK_KP_7: return KeyCode::KP7;
    case XK_KP_8: return KeyCode::KP8;
    case XK_KP_9: return KeyCode::KP9;
    case XK_KP_0: return KeyCode::KP0;
    case XK_KP_Decimal: return KeyCode::KPPeriod;
    case XK_Shift_L: return KeyCode::LShift;
    case XK_Shift_R: return KeyCode::RShift;
    case XK_Control_L: return KeyCode::LCtrl;
    case XK_Control_R: return KeyCode::RCtrl;
    case XK_Alt_L: return KeyCode::LAlt;
    case XK_Alt_R: return KeyCode::RAlt;
    case XK_Super_L: return KeyCode::LGui;
    case XK_Super_R: return KeyCode::RGui;
    default: return KeyCode::Unknown;
    }
  }

  int modifierForKeyCode(KeyCode key_code) {
    switch (key_code) {
    case KeyCode::LShift:
    case KeyCode::RShift: return kModifierShift;
    case KeyCode::LCtrl:
    case KeyCode::RCtrl: return kModifierRegCtrl;
    case KeyCode::LAlt:
    case KeyCode::RAlt: return kModifierAlt;
    case KeyCode::LGui:
    case KeyCode::RGui: return kModifierMeta;
    default: return 0;
    }
  }

  static std::string lookupText(XIC input_context, XKeyEvent* event) {
    static constexpr int kMaxCharacters = 32;
    std::string text(kMaxCharacters, '\0');
    if (input_context == nullptr) {
      text.resize(XLookupString(event, text.data(), text.size(), nullptr, nullptr));
      return text;
    }

    Status status;
    int length = Xutf8LookupString(input_context, event, text.data(), text.size(), nullptr, &status);
    if (status == XBufferOverflow) {
      text.resize(length);
      length = Xutf8LookupString(input_context, event, text.data(), text.size(), nullptr, &status);
    }
    text.resize(length);
    return text;
  }

  static KeySym lookupKeysym(XKeyEvent* event) {
    KeySym keysym = XLookupKeysym(event, 0);
    if (IsKeypadKey(keysym))
      XLookupString(event, nullptr, 0, &keysym, nullptr);
    return keysym;
  }

  std::string fileUri(const std::string& path) {
    static constexpr char kHex[] = "0123456789ABCDEF";

    std::string result = "file://";
    for (unsigned char c : path) {
      if (std::isalnum(c) || c == '/' || c == '-' || c == '_' || c == '.' || c == '~')
        result += c;
      else {
        result += '%';
        result += kHex[c >> 4];
        result += kHex[c & 0xf];
      }
    }
    return result;
  }

  // FEATHERS: A DROPPED URI AS A LOCAL PATH: every RFC 8089 local form (fileUriToPath), a foreign host's refused with a trace line.
  std::string filePath(const std::string& uri) {
    char host[256] = {};
    if (gethostname(host, sizeof host - 1) != 0)
      host[0] = 0;
    std::string refusal;
    std::string path = fileUriToPath(uri, host, &refusal);
    if (!refusal.empty() && dragDropTraced()) {
      std::string line = "xdnd dropped URI refused: " + uri + ": " + refusal;
      traceDragDrop(line.c_str());
    }
    return path;
  }

  ::Window WindowX11::dragDropTarget() const {
    ::Window window = x11_->rootWindow();
    while (window) {
      Atom actual_type;
      int actual_format = 0;
      unsigned long num_items = 0, bytes_after = 0;
      unsigned char* version = nullptr;
      XGetWindowProperty(x11_->display(), window, x11_->dndAware(), 0, 1, False, XA_ATOM,
                         &actual_type, &actual_format, &num_items, &bytes_after, &version);
      if (version)
        XFree(version);
      if (num_items)
        return window;

      ::Window root_return, child_return = None;
      int root_x, root_y, win_x, win_y;
      unsigned int mask_return;
      if (!XQueryPointer(x11_->display(), window, &root_return, &child_return, &root_x, &root_y,
                         &win_x, &win_y, &mask_return))
        return 0;
      window = child_return;
    }
    return 0;
  }

  ::Window WindowX11::dragDropReceiver(::Window target) const {
    ::Window proxy = dragDropProxy(target);
    return proxy ? proxy : target;
  }

  void WindowX11::sendDragDropEnter(::Window source, ::Window target) const {
    XClientMessageEvent message;
    memset(&message, 0, sizeof(message));
    message.type = ClientMessage;
    message.display = x11_->display();
    message.window = target;
    message.message_type = x11_->dndEnter();
    message.format = 32;
    message.data.l[0] = source;
    message.data.l[1] = 5 << 24;
    message.data.l[2] = x11_->dndUriList();
    message.data.l[3] = None;
    message.data.l[4] = None;

    XSendEvent(x11_->display(), dragDropReceiver(target), False, 0, reinterpret_cast<XEvent*>(&message));
    XFlush(x11_->display());
  }

  void WindowX11::sendDragDropLeave(::Window source, ::Window target) const {
    XEvent message;
    memset(&message, 0, sizeof(message));
    message.xclient.type = ClientMessage;
    message.xclient.display = x11_->display();
    message.xclient.window = target;
    message.xclient.message_type = x11_->dndLeave();
    message.xclient.format = 32;
    message.xclient.data.l[0] = source;

    XSendEvent(x11_->display(), dragDropReceiver(target), False, 0, &message);
    XFlush(x11_->display());
  }

  void WindowX11::sendDragDropPosition(::Window source, ::Window target, int x, int y,
                                       unsigned long time) const {
    XEvent message;
    memset(&message, 0, sizeof(message));
    message.xclient.type = ClientMessage;
    message.xclient.display = x11_->display();
    message.xclient.window = target;
    message.xclient.message_type = x11_->dndPosition();
    message.xclient.format = 32;
    message.xclient.data.l[0] = source;
    message.xclient.data.l[2] = ((x & 0xffff) << 16) | (y & 0xffff);
    message.xclient.data.l[3] = time;
    message.xclient.data.l[4] = x11_->dndActionCopy();

    XSendEvent(x11_->display(), dragDropReceiver(target), False, 0, &message);
    XFlush(x11_->display());
  }

  ::Window WindowX11::dragDropProxy(::Window window) const {
    Atom actual_type;
    int actual_format;
    unsigned long num_items = 0, bytes_after = 0;
    unsigned char* proxy_data = nullptr;
    XGetWindowProperty(x11_->display(), window, x11_->dndProxy(), 0, ~0, False, AnyPropertyType,
                       &actual_type, &actual_format, &num_items, &bytes_after, &proxy_data);
    ::Window result = 0;
    if (proxy_data && num_items * actual_format == 32)
      result = reinterpret_cast<long*>(proxy_data)[0];
    if (proxy_data)
      XFree(proxy_data);
    return result;
  }

  void WindowX11::sendDragDropStatus(::Window source, ::Window target, bool accept_drag) const {
    ::Window receiver = dragDropReceiver(target);

    XEvent message { 0 };
    message.xclient.type = ClientMessage;
    message.xclient.display = x11_->display();
    message.xclient.window = receiver;
    message.xclient.message_type = x11_->dndStatus();
    message.xclient.format = 32;
    message.xclient.data.l[0] = source;
    message.xclient.data.l[2] = 1;
    message.xclient.data.l[3] = 0;
    if (accept_drag) {
      message.xclient.data.l[1] = 1;
      message.xclient.data.l[4] = x11_->dndActionCopy();
    }
    else {
      message.xclient.data.l[1] = 0;
      message.xclient.data.l[4] = x11_->dndActionNone();
    }


    XSendEvent(x11_->display(), receiver, False, NoEventMask, &message);
  }

  void WindowX11::sendDragDropDrop(::Window source, ::Window target) const {
    XEvent message;
    memset(&message, 0, sizeof(message));
    message.xclient.type = ClientMessage;
    message.xclient.display = x11_->display();
    message.xclient.window = target;
    message.xclient.message_type = x11_->dndDrop();
    message.xclient.format = 32;
    message.xclient.data.l[0] = source;
    message.xclient.data.l[2] = CurrentTime;

    XSendEvent(x11_->display(), dragDropReceiver(target), False, 0, &message);
  }

  void WindowX11::sendDragDropSelectionNotify(XSelectionRequestEvent* request) const {
    X11Connection::DisplayLock lock(x11_);

    XSelectionEvent result = { 0 };
    result.type = SelectionNotify;
    result.display = request->display;
    result.requestor = request->requestor;

    result.selection = request->selection;

    result.time = request->time;
    result.target = request->target;
    result.property = None;

    if (request->target == x11_->targets()) {
      Atom supported_types[] = { x11_->dndUriList() };
      XChangeProperty(request->display, request->requestor, request->property, XA_ATOM, 32,
                      PropModeReplace, (unsigned char*)supported_types, 1);
      result.property = request->property;
    }
    else if (request->target == x11_->dndUriList()) {
      std::string selection_data;
      for (const auto& drag_drop_file : drag_drop_files_)
        selection_data += fileUri(drag_drop_file) + "\r\n";

      XChangeProperty(request->display, request->requestor, request->property, request->target, 8,
                      PropModeReplace, (unsigned char*)selection_data.c_str(), selection_data.length());
      result.property = request->property;
    }

    XSendEvent(request->display, result.requestor, 0, NoEventMask, (XEvent*)&result);
  }

  void WindowX11::sendDragDropFinished(::Window source, ::Window target, bool accepted_drag) const {
    ::Window receiver = dragDropReceiver(target);

    XEvent message;
    memset(&message, 0, sizeof(message));
    message.xclient.type = ClientMessage;
    message.xclient.display = x11_->display();
    message.xclient.window = receiver;
    message.xclient.message_type = x11_->dndFinished();
    message.xclient.format = 32;
    message.xclient.data.l[0] = source;

    if (accepted_drag) {

      message.xclient.data.l[1] = 1;
      message.xclient.data.l[2] = x11_->dndActionCopy();
    }
    else {
      message.xclient.data.l[1] = 0;
      message.xclient.data.l[2] = x11_->dndActionNone();
    }

    XSendEvent(x11_->display(), receiver, False, NoEventMask, &message);
  }

  void WindowX11::processPluginFdEvents() {
    bool timer_fired = false;
    XEvent event;
    while (XPending(x11_->display())) {
      XNextEvent(x11_->display(), &event);
      if (XFilterEvent(&event, None))
        continue;

      if (event.type == ConfigureNotify && (event.xany.window == window_handle_ || event.xany.window == parent_handle_))
        last_configure_ = std::chrono::steady_clock::now(); // FEATHERS: trace only (pointerContext's configure_age)
      if (event.xany.window == parent_handle_ && event.type == ConfigureNotify) {
        XWindowAttributes attributes;
        Status status;
        {
          X11Connection::DisplayLock lock(x11_);
          status = XGetWindowAttributes(x11_->display(), parent_handle_, &attributes);
        }
        if (status)
          setNativeWindowSize(attributes.width, attributes.height);
      }
      else if (event.xany.window == window_handle_ && event.type == ClientMessage &&
               event.xclient.message_type == x11_->timerEvent()) {
        clearTick();
        if (!timer_fired) {
          timer_fired = true;
          drawCallback(drawTime());
        }
      }
      // Feathers (re-port of fork aa0111f): the window manager's close, for this window or any other
      // visage window whose events arrive on this connection (a plugin's popout).
      else if (event.type == DestroyNotify ||
               (event.type == ClientMessage && event.xclient.data.l[0] == x11_->deleteMessage())) {
        WindowX11* target = NativeWindowLookup::instance().findWindow(event.xany.window);
        if (target == nullptr && event.xany.window == window_handle_)
          target = this;
        if (target)
          target->handleCloseRequested();
      }
      else if (event.xany.window == window_handle_ || event.xany.window == parent_handle_ ||
               (catcher_ != 0 && event.xany.window == catcher_)) // FEATHERS: XDND sent to the catcher is ours to answer
        processEvent(event);
      // Feathers (re-port of fork 7f63ac0): another window's events are dispatched, not dropped.
      else if (WindowX11* other = NativeWindowLookup::instance().findWindow(event.xany.window))
        other->handlePluginFdEvent(event);
    }
    if (isPluginWindow())
      updateCatcher(); // FEATHERS: every pump re-decides the catcher
  }

  void WindowX11::handlePluginFdEvent(XEvent& event) {
    if (event.type == ClientMessage && event.xclient.message_type == x11_->timerEvent()) {
      clearTick();
      drawCallback(drawTime());
      return;
    }
    processEvent(event);
  }

  void WindowX11::processMessageWindowEvent(X11Connection* x11, XEvent& event) {
    switch (event.type) {
    case SelectionRequest: {
      X11Connection::DisplayLock lock(x11);
      XSelectionRequestEvent* request = &event.xselectionrequest;

      XSelectionEvent result = { 0 };
      result.type = SelectionNotify;
      result.display = request->display;
      result.requestor = request->requestor;
      result.selection = request->selection;
      result.time = request->time;
      result.target = request->target;
      result.property = None;

      if (request->target == x11->targets()) {
        Atom supported_types[] = { x11->targets(), x11->utf8String(), XA_STRING };
        XChangeProperty(request->display, request->requestor, request->property, XA_ATOM, 32,
                        PropModeReplace, (unsigned char*)supported_types, 3);
        result.property = request->property;
      }
      else if (request->target == x11->utf8String() || request->target == XA_STRING) {
        std::string text = request->target == XA_STRING ? utf8ToLatin1(_clipboard_text) : _clipboard_text;
        XChangeProperty(request->display, request->requestor, request->property, request->target, 8,
                        PropModeReplace, (unsigned char*)text.c_str(), text.length());
        result.property = request->property;
      }

      XSendEvent(request->display, result.requestor, 0, NoEventMask, (XEvent*)&result);
      break;
    }
    }
  }

  void WindowX11::setDragDropFiles(std::string uri_list) {
    if (!uri_list.empty() && uri_list.back() == 0)
      uri_list.pop_back();

    std::stringstream stream(uri_list);
    std::string line;
    drag_drop_files_.clear();
    while (std::getline(stream, line)) {
      std::string trimmed = String(line).trim().toUtf8();
      if (!trimmed.empty() && trimmed[0] != '#') {
        std::string path = filePath(trimmed);
        if (!path.empty())
          drag_drop_files_.push_back(path);
      }
    }
  }

  static bool changesFocus(const XFocusChangeEvent& event) {
    return event.mode != NotifyGrab && event.mode != NotifyUngrab && event.detail != NotifyPointer;
  }

  void WindowX11::setFallbackText(const std::string& text) {
    fallback_text_ = text;
    if (fallback_text_.empty() || window_handle_ == 0)
      return;

    X11Connection::DisplayLock lock(x11_);
    ::Display* display = x11_->display();
    XUngrabKey(display, AnyKey, AnyModifier, window_handle_);
    XSetWindowBackground(display, window_handle_, 0x202024);
    drawFallbackText();
  }

  // Core X drawing only: there is no GPU to draw with. The caller holds the display lock.
  void WindowX11::drawFallbackText() {
    static constexpr int kMargin = 16;

    ::Display* display = x11_->display();
    XWindowAttributes attributes;
    if (!XGetWindowAttributes(display, window_handle_, &attributes))
      return;

    GC gc = XCreateGC(display, window_handle_, 0, nullptr);
    XFontStruct* font = XLoadQueryFont(display, "10x20");
    if (font == nullptr)
      font = XLoadQueryFont(display, "fixed");
    if (font)
      XSetFont(display, gc, font->fid);

    XClearWindow(display, window_handle_);
    XSetForeground(display, gc, 0xe8e8e8);

    int line_height = font ? font->ascent + font->descent + 2 : 16;
    int glyph_width = font ? font->max_bounds.width : 8;
    size_t columns = std::max(1, (attributes.width - 2 * kMargin) / std::max(1, glyph_width));
    int y = kMargin + (font ? font->ascent : 12);

    std::stringstream stream(fallback_text_);
    std::string line;
    while (std::getline(stream, line)) {
      do {
        size_t length = line.size();
        if (length > columns) {
          size_t space = line.rfind(' ', columns);
          length = space == std::string::npos || space == 0 ? columns : space;
        }
        XDrawString(display, window_handle_, gc, kMargin, y, line.c_str(), static_cast<int>(length));
        y += line_height;
        line.erase(0, length);
        while (!line.empty() && line.front() == ' ')
          line.erase(0, 1);
      } while (!line.empty());
    }

    if (font)
      XFreeFont(display, font);
    XFreeGC(display, gc);
    XFlush(display);
  }

  void WindowX11::processEvent(XEvent& event) {
    if (!fallback_text_.empty() && event.xany.window == window_handle_) {
      switch (event.type) {
      case Expose:
      case ConfigureNotify: {
        if (event.type == ConfigureNotify || event.xexpose.count == 0) {
          X11Connection::DisplayLock lock(x11_);
          drawFallbackText();
        }
        if (event.type == Expose)
          return;
        break;
      }
      case ButtonPress:
      case ButtonRelease:
      case MotionNotify:
      case EnterNotify:
      case LeaveNotify:
      case KeyPress:
      case KeyRelease: return;
      default: break;
      }
    }
    if (fixes_event_base_ >= 0 && event.type == fixes_event_base_ + 0) { // XFixesSelectionNotify
      const auto* notice = reinterpret_cast<const FixesSelectionNotify*>(&event);
      if (notice->selection == x11_->dndSelection())
        handleDragOwner(notice->subtype == 0 ? notice->owner : None); // a destroyed owner window or a closed client: the drag ended
      return;
    }
    switch (event.type) {
    case Expose: {
      handleExposed(event.xexpose.x, event.xexpose.y, event.xexpose.width, event.xexpose.height);
      break;
    }
    case ClientMessage: {
      if (event.xclient.message_type == x11_->dndEnter()) {
        catcher_entered_ = true; // FEATHERS: trace only: this drag has had an Enter, whenever it came
        X11Connection::DisplayLock lock(x11_);
        if (dragDropTraced()) {
          std::string line = "xdnd enter to=0x" + toHex(event.xclient.window) + " source=0x" +
                             toHex(static_cast<unsigned long>(event.xclient.data.l[0])) +
                             " version=" + std::to_string((event.xclient.data.l[1] >> 24) & 0xff) +
                             " types=" + offeredTypes(x11_->display(), event.xclient, XInternAtom(x11_->display(), "XdndTypeList", False)) +
                             " asking=text/uri-list";
          traceDragDrop(line.c_str());
        }
        drag_drop_traced_position_.clear();
        drag_drop_files_.clear();
        drag_drop_incremental_ = false;
        drag_drop_data_.clear();
        XConvertSelection(x11_->display(), x11_->dndSelection(), x11_->dndUriList(),
                          x11_->dndUriList(), window_handle_, CurrentTime);
        XFlush(x11_->display());
        sendDragDropStatus(event.xclient.window, event.xclient.data.l[0], false);
      }
      else if (event.xclient.message_type == x11_->dndLeave()) {
        hideCatcher("Leave");
        traceDragDrop("xdnd leave");
        handleFileDragLeave();
      }
      else if (event.xclient.message_type == x11_->dndDrop()) {
        bool success = handleFileDrop(drag_drop_target_x_, drag_drop_target_y_, drag_drop_files_);
        if (dragDropTraced()) {
          std::string line = "xdnd drop at=" + std::to_string(drag_drop_target_x_) + "," + std::to_string(drag_drop_target_y_) +
                             " files=" + std::to_string(drag_drop_files_.size()) + (success ? " taken" : " refused");
          traceDragDrop(line.c_str());
        }
        sendDragDropFinished(event.xclient.window, event.xclient.data.l[0], success);
        hideCatcher("Drop answered with Finished");
      }
      else if (event.xclient.message_type == x11_->dndPosition()) {
        int win_x = 0;
        int win_y = 0;
        ::Window child_return;
        XTranslateCoordinates(x11_->display(), window_handle_, x11_->rootWindow(), 0, 0, &win_x,
                              &win_y, &child_return);

        drag_drop_target_x_ = static_cast<short>(event.xclient.data.l[2] >> 16) - win_x;
        drag_drop_target_y_ = static_cast<short>(event.xclient.data.l[2] & 0xffff) - win_y;
        bool accepts = handleFileDrag(drag_drop_target_x_, drag_drop_target_y_, drag_drop_files_);
        if (dragDropTraced()) {
          // ONE LINE PER CHANGE, not per motion: the window it came to, whether the data has arrived, and what we answered.
          std::string line = "xdnd position to=0x" + toHex(event.xclient.window) + " files=" + std::to_string(drag_drop_files_.size()) +
                             " status=" + (accepts ? "accept(copy)" : "refuse(none)");
          if (line != drag_drop_traced_position_) {
            drag_drop_traced_position_ = line;
            line += " at=" + std::to_string(drag_drop_target_x_) + "," + std::to_string(drag_drop_target_y_) +
                    (accepts ? " (a frame takes the files)" : drag_drop_files_.empty() ? " (no file list has arrived)" : " (no frame here takes them)");
            traceDragDrop(line.c_str());
          }
        }
        sendDragDropStatus(event.xclient.window, event.xclient.data.l[0], accepts);
      }
      else if (event.xclient.message_type == x11_->dndStatus()) {
        if (event.xclient.data.l[0] == drag_drop_out_state_.target)
          drag_drop_out_state_.accepted = event.xclient.data.l[1] & 1;
      }
      else if (event.xclient.message_type == x11_->dndFinished()) {
        cleanupDragDropSource();
        drag_drop_out_state_ = {};
        setCursorStyleX11(MouseCursor::Arrow);
      }
      break;
    }
    case SelectionRequest: {
      X11Connection::DisplayLock lock(x11_);
      XSelectionRequestEvent* request = &event.xselectionrequest;
      if (request->selection == x11_->dndSelection())
        sendDragDropSelectionNotify(request);
      else
        processMessageWindowEvent(x11_, event);
      break;
    }
    case SelectionNotify: {
      X11Connection::DisplayLock lock(x11_);
      if (event.xselection.selection == x11_->dndSelection() && event.xselection.property) {
        std::string uri_list;
        Atom type = takeWindowProperty(x11_->display(), event.xselection.requestor,
                                       event.xselection.property, uri_list);
        drag_drop_incremental_ = type == x11_->incr();
        if (!drag_drop_incremental_ && type != None)
          setDragDropFiles(uri_list);
        if (dragDropTraced()) {
          std::string line = "xdnd data type=" + atomName(x11_->display(), type) + " bytes=" + std::to_string(uri_list.size()) +
                             " files=" + std::to_string(drag_drop_files_.size()) +
                             (drag_drop_files_.empty() ? std::string() : " first=" + drag_drop_files_.front());
          traceDragDrop(line.c_str());
        }
      }
      else if (event.xselection.selection == x11_->dndSelection() && dragDropTraced()) {
        traceDragDrop("xdnd data refused: the source gave no text/uri-list (property None)");
      }
      break;
    }
    case PropertyNotify: {
      if (!drag_drop_incremental_ || event.xproperty.atom != x11_->dndUriList() ||
          event.xproperty.state != PropertyNewValue)
        break;

      X11Connection::DisplayLock lock(x11_);
      std::string chunk;
      if (takeWindowProperty(x11_->display(), window_handle_, event.xproperty.atom, chunk) == None)
        break;

      if (chunk.empty()) {
        drag_drop_incremental_ = false;
        setDragDropFiles(drag_drop_data_);
        if (dragDropTraced()) {
          std::string line = "xdnd data (incremental) bytes=" + std::to_string(drag_drop_data_.size()) +
                             " files=" + std::to_string(drag_drop_files_.size());
          traceDragDrop(line.c_str());
        }
        drag_drop_data_.clear();
      }
      else
        drag_drop_data_ += chunk;
      break;
    }
    case MotionNotify: {
      last_active_window_ = this;

      if (window_operation_ & kMoveWindow) {
        X11Connection::DisplayLock lock(x11_);
        int x_offset = event.xmotion.x_root - dragging_window_position_.x;
        int y_offset = event.xmotion.y_root - dragging_window_position_.y;
        XMoveWindow(x11_->display(), window_handle_, x_offset, y_offset);
      }
      else if (window_operation_) {
        X11Connection::DisplayLock lock(x11_);
        ::Window root;
        int window_x, window_y;
        unsigned int window_width, window_height, border, depth;
        ::Window child;
        if (!XGetGeometry(x11_->display(), window_handle_, &root, &window_x, &window_y,
                          &window_width, &window_height, &border, &depth) ||
            !XTranslateCoordinates(x11_->display(), window_handle_, x11_->rootWindow(), 0, 0,
                                   &window_x, &window_y, &child)) {
          break;
        }
        int window_right = window_x + window_width;
        int window_bottom = window_y + window_height;

        if (window_operation_ & kResizeLeft)
          window_x = std::min(window_right - kMinWidth, event.xmotion.x_root);
        else if (window_operation_ & kResizeRight)
          window_right = std::max(window_x + kMinHeight, event.xmotion.x_root);
        if (window_operation_ & kResizeTop)
          window_y = std::min(window_bottom - kMinHeight, event.xmotion.y_root);
        else if (window_operation_ & kResizeBottom)
          window_bottom = std::max(window_y + kMinHeight, event.xmotion.y_root);

        XMoveResizeWindow(x11_->display(), window_handle_, window_x, window_y,
                          window_right - window_x, window_bottom - window_y);
      }

      int last_hover_operation = hover_window_operation_;
      hover_window_operation_ = resizeOperationForPosition(event.xmotion.x, event.xmotion.y);
      if (hover_window_operation_)
        setCursorStyleX11(windowResizeCursor(hover_window_operation_));
      else if (last_hover_operation)
        setCursorStyleX11(MouseCursor::Arrow);

      if (drag_drop_out_state_.dragging) {
        ::Window last_target = drag_drop_out_state_.target;
        if (event.xmotion.x >= 0 && event.xmotion.x < clientWidth() && event.xmotion.y >= 0 &&
            event.xmotion.y < clientHeight()) {
          drag_drop_out_state_.target = 0;
          handleFileDrag(event.xmotion.x, event.xmotion.y, drag_drop_files_);
        }
        else {
          if (drag_drop_out_state_.target == 0)
            handleFileDragLeave();

          drag_drop_out_state_.target = dragDropTarget();
        }
        if (last_target != drag_drop_out_state_.target) {
          drag_drop_out_state_.accepted = false;
          if (last_target)
            sendDragDropLeave(window_handle_, last_target);
          if (drag_drop_out_state_.target)
            sendDragDropEnter(window_handle_, drag_drop_out_state_.target);
        }
        if (drag_drop_out_state_.target)
          sendDragDropPosition(window_handle_, drag_drop_out_state_.target, event.xmotion.x_root,
                               event.xmotion.y_root, event.xmotion.time);
        break;
      }
      if (mouseRelativeMode() && mouse_down_position_ == IPoint(event.xmotion.x, event.xmotion.y))
        break;

      if (window_operation_ == 0) {
        handleMouseMove(event.xmotion.x, event.xmotion.y, mouseButtonState(event.xmotion.state),
                        modifierStateFromMask(event.xmotion.state));
        if (mouseRelativeMode())
          setNativeCursorPosition(mouse_down_position_);
      }
      break;
    }
    case ButtonPress: {
      if (event.xbutton.button >= 4 && event.xbutton.button <= 7) {
        float y = (event.xbutton.button == 4 ? 1.0f : 0.0f) - (event.xbutton.button == 5 ? 1.0f : 0.0f);
        float x = (event.xbutton.button == 7 ? 1.0f : 0.0f) - (event.xbutton.button == 6 ? 1.0f : 0.0f);
        handleMouseWheel(x, y, event.xbutton.x, event.xbutton.y,
                         mouseButtonState(event.xbutton.state), modifierStateFromMask(event.xbutton.state));
      }
      else {
        MouseButton button = buttonFromEvent(event);
        if (button == kMouseButtonNone)
          passEventToParent(event);
        else
          handleMouseDown(button, event.xbutton.x, event.xbutton.y,
                          mouseButtonState(event.xbutton.state) | button,
                          modifierStateFromMask(event.xbutton.state));

        HitTestResult hit_test = handleHitTest(event.xbutton.x, event.xbutton.y);

        window_operation_ = resizeOperationForPosition(event.xbutton.x, event.xbutton.y);
        if (hit_test == HitTestResult::TitleBar && window_operation_ == 0) {
          ::Window child;
          int window_x, window_y;
          if (XTranslateCoordinates(x11_->display(), window_handle_, x11_->rootWindow(), 0, 0,
                                    &window_x, &window_y, &child)) {
            window_operation_ = kMoveWindow;
            dragging_window_position_ = { event.xbutton.x_root - window_x, event.xbutton.y_root - window_y };
          }
        }

        mouse_down_position_ = { event.xbutton.x, event.xbutton.y };

        drag_drop_out_state_.dragging = isDragDropSource();
        if (drag_drop_out_state_.dragging) {
          XSetSelectionOwner(x11_->display(), x11_->dndSelection(), window_handle_, event.xmotion.time);

          setCursorStyleX11(MouseCursor::MultiDirectionalResize);
          drag_drop_files_.clear();
          drag_drop_files_.push_back(startDragDropSource());
        }
      }
      break;
    }
    case ButtonRelease: {
      window_operation_ = 0;
      MouseButton button = buttonFromEvent(event);
      HitTestResult hit_test = currentHitTest();
      if (drag_drop_out_state_.dragging && button == kMouseButtonLeft) {
        bool inside = event.xbutton.x >= 0 && event.xbutton.x < clientWidth() &&
                      event.xbutton.y >= 0 && event.xbutton.y < clientHeight();
        if (!inside && drag_drop_out_state_.target && drag_drop_out_state_.accepted) {
          sendDragDropDrop(window_handle_, drag_drop_out_state_.target);
          drag_drop_out_state_.dragging = false;
        }
        else {
          if (drag_drop_out_state_.target)
            sendDragDropLeave(window_handle_, drag_drop_out_state_.target);
          if (inside)
            handleFileDrop(event.xbutton.x, event.xbutton.y, drag_drop_files_);
          cleanupDragDropSource();
          drag_drop_out_state_ = {};
          setCursorStyleX11(MouseCursor::Arrow);
        }
      }
      if (button == kMouseButtonNone)
        passEventToParent(event);
      else
        handleMouseUp(button, event.xbutton.x, event.xbutton.y,
                      mouseButtonState(event.xbutton.state) & ~button,
                      modifierStateFromMask(event.xbutton.state));

      if (button == kMouseButtonLeft) {
        if (hit_test == HitTestResult::CloseButton &&
            handleHitTest(event.xbutton.x, event.xbutton.y) == HitTestResult::CloseButton) {
          close();
        }
        else if (hit_test == HitTestResult::MaximizeButton &&
                 handleHitTest(event.xbutton.x, event.xbutton.y) == HitTestResult::MaximizeButton) {
          sendMaximizeState(x11_, window_handle_, kNetWmStateToggle);
        }
        else if (hit_test == HitTestResult::MinimizeButton &&
                 handleHitTest(event.xbutton.x, event.xbutton.y) == HitTestResult::MinimizeButton) {
          Atom wm_change_state = XInternAtom(x11_->display(), "WM_CHANGE_STATE", False);
          XEvent min_event = {};
          min_event.xclient.type = ClientMessage;
          min_event.xclient.message_type = wm_change_state;
          min_event.xclient.display = x11_->display();
          min_event.xclient.window = window_handle_;
          min_event.xclient.format = 32;
          min_event.xclient.data.l[0] = IconicState;

          XSendEvent(x11_->display(), x11_->rootWindow(), False,
                     SubstructureRedirectMask | SubstructureNotifyMask, &min_event);
          XFlush(x11_->display());
        }
      }
      break;
    }
    case FocusIn: {
      if (input_context_)
        XSetICFocus(input_context_);
      if (changesFocus(event.xfocus))
        handleFocusGained();
      break;
    }
    case FocusOut: {
      // WHILE THE KEYBOARD IS GRABBED, THE FOCUS GOING ELSEWHERE IS NOT A LOSS: every key still comes
      // here. A host whose window takes the X focus back (Bitwig's does) would otherwise end the text
      // entry that asked for the grab the moment it began (Feathers, 2026-11-05, measured in
      // tools/key-probe). releaseKeyboardForWindow reports the loss if the focus is elsewhere then.
      if (keyboard_grabbed_)
        break;
      if (input_context_)
        XUnsetICFocus(input_context_);
      if (changesFocus(event.xfocus))
        handleFocusLost();
      break;
    }
    case EnterNotify: {
      handleMouseEnter(event.xcrossing.x, event.xcrossing.y);
      break;
    }
    case LeaveNotify: {
      handleMouseLeave(mouseButtonState(event.xcrossing.state), modifierStateFromMask(event.xcrossing.state));
      break;
    }
    case KeyPress: {
      // Feathers, 2026-11-05 (Bitwig on X11: no capitals in preset names). A FORWARDED KEY CARRIES
      // WHATEVER STATE ITS SENDER WROTE: a host that holds the focus and passes keys on with
      // XSendEvent may leave out Shift and Lock. The server's state is what the user is holding, so
      // for a sent event Shift and Lock are taken from it as well.
      XKeyEvent key_event = event.xkey;
      if (event.xkey.send_event) {
        ::Window root_return = 0, child_return = 0;
        int root_x = 0, root_y = 0, win_x = 0, win_y = 0;
        unsigned int mask_return = 0;
        {
          X11Connection::DisplayLock lock(x11_);
          XQueryPointer(x11_->display(), window_handle_, &root_return, &child_return, &root_x,
                        &root_y, &win_x, &win_y, &mask_return);
        }
        key_event.state |= mask_return & (ShiftMask | LockMask);
      }
      int modifier_state = modifierStateFromMask(key_event.state);
      std::string text = lookupText(input_context_, &key_event);
      KeySym keysym = lookupKeysym(&key_event);
      bool repeat = pressed_[keysym];
      pressed_[keysym] = true;
      KeyCode key_code = translateKeyCode(keysym);
      bool used = false;
      if (key_code != KeyCode::Unknown)
        used = handleKeyDown(key_code, modifier_state | modifierForKeyCode(key_code), repeat);
      else
        used = textEntryOwnsUnnamedKey(keysym, modifier_state);

      bool shortcut = modifier_state & (kModifierRegCtrl | kModifierAlt | kModifierMeta);
      if (!shortcut && !text.empty() && text[0] < 127)
        handleTextInput(text);

      // REMEMBERED BY KEYCODE (a release's keysym can differ from its press's), so the release of a
      // key we used is ours too: see KeyRelease.
      if (used)
        used_presses_[event.xkey.keycode] = true;
      else
        used_presses_.erase(event.xkey.keycode);

      // A LOCK KEY IS THE HOST'S WHATEVER A FIELD DOES WITH IT: Caps Lock switches a host's own keyboard
      // mode (Bitwig's computer keyboard), so a press or release it never hears leaves it in the mode when
      // the lock has gone off. A text field uses every key it has no other use for, Caps Lock included.
      if (!used || isLockKey(keysym))
        passEventToParent(event);
      break;
    }
    case KeyRelease: {
      KeySym keysym = lookupKeysym(&event.xkey);
      pressed_[keysym] = false;
      KeyCode key_code = translateKeyCode(keysym);
      bool used = false;
      int modifier_state = modifierStateFromMask(event.xkey.state);
      if (key_code != KeyCode::Unknown)
        used = handleKeyUp(key_code, modifier_state & ~modifierForKeyCode(key_code));
      else
        used = textEntryOwnsUnnamedKey(keysym, modifier_state);

      // A RELEASE WHOSE PRESS WE USED IS OURS: the host never saw that press, so a lone release is a
      // key it never had. It happens whenever the press ends what had the focus (Enter saving a
      // name: the release then finds a frame that does not want it).
      if (used_presses_.erase(event.xkey.keycode) > 0)
        used = true;

      if (!used || isLockKey(keysym))
        passEventToParent(event);
      break;
    }
    case ConfigureNotify: {
      updateMonitor(event.xconfigure.width, event.xconfigure.height);
      IPoint dimensions = retrieveWindowDimensions();
      if (dimensions.x != clientWidth() || dimensions.y != clientHeight()) {
        handleResized(dimensions.x, dimensions.y);
        drawCallback(drawTime());
      }
      break;
    }
    case VisibilityNotify: {
      setVisible(event.xvisibility.state != VisibilityFullyObscured);
      break;
    }
    case MapNotify:
    case UnmapNotify: {
      X11Connection::DisplayLock lock(x11_);
      XWindowAttributes attributes;
      setVisible(XGetWindowAttributes(x11_->display(), window_handle_, &attributes) &&
                 attributes.map_state == IsViewable);
      break;
    }
    }
  }

  void WindowX11::runEventLoop() {
    X11Connection* x11 = x11_;
    Display* display = x11->display();

    fd_set read_fds;
    unsigned int fd = ConnectionNumber(display);

    XEvent event;
    bool running = true;
    while (running) {
      FD_ZERO(&read_fds);
      FD_SET(fd, &read_fds);

      int result = 0;
      if (!XPending(display))
        result = select(fd + 1, &read_fds, nullptr, nullptr, nullptr);

      if (result == -1 && errno != EINTR)
        running = false;

      while (running && XPending(display)) {
        XNextEvent(display, &event);
        if (XFilterEvent(&event, None))
          continue;

        WindowX11* window = NativeWindowLookup::instance().findWindow(event.xany.window);
        if (window == nullptr) {
          if (event.type == SelectionRequest)
            processMessageWindowEvent(x11, event);
          continue;
        }

        if (event.type == Expose) {
          int height = window->clientHeight();
          if (window->decoration_ != Decoration::Native)
            window->handleResized(window->clientWidth(), height + 1);
          window->handleResized(window->clientWidth(), height);
        }

        if (event.type == ClientMessage && event.xclient.message_type == x11->timerEvent()) {
          window->clearTick();
          window->drawCallback(window->drawTime());
          continue;
        }

        if (event.type == DestroyNotify ||
            (event.type == ClientMessage && event.xclient.data.l[0] == x11->deleteMessage())) {
          if (window->handleCloseRequested()) {
            NativeWindowLookup::instance().removeWindow(window);
            window->hide();
            if (!NativeWindowLookup::instance().anyWindowOpen())
              running = false;
          }
        }
        else
          window->processEvent(event);
      }
    }
  }

  void WindowX11::windowContentsResized(int width, int height) {
    X11Connection::DisplayLock lock(x11_);
    XResizeWindow(x11_->display(), window_handle_, width, height);
    XSync(x11_->display(), False);
  }

  void WindowX11::show() {
    setMinimumSizeHints();

    {
      X11Connection::DisplayLock lock(x11_);
      XMapWindow(x11_->display(), window_handle_);
      XSetWMProtocols(x11_->display(), window_handle_, x11_->deleteMessageRef(), 1);
      XFlush(x11_->display());
    }
    handleWindowShown();
  }

  void WindowX11::showMaximized() {
    show();
    sendMaximizeState(x11_, window_handle_, kNetWmStateAdd);

    for (int retries = 0; retries < 10; ++retries) {
      Thread::sleep(10);
      XEvent e;
      if (XCheckTypedWindowEvent(x11_->display(), window_handle_, ConfigureNotify, &e)) {
        visage::IPoint dimensions = retrieveWindowDimensions();
        handleResized(dimensions.x, dimensions.y);
        return;
      }
    }
  }

  void WindowX11::hide() {
    {
      X11Connection::DisplayLock lock(x11_);
      ::Display* display = x11_->display();
      XUnmapWindow(display, window_handle_);
      XFlush(display);
    }
    handleWindowHidden();
  }

  void WindowX11::close() {
    XEvent close_event = {};
    close_event.xclient.type = ClientMessage;
    close_event.xclient.window = window_handle_;
    close_event.xclient.message_type = XInternAtom(x11_->display(), "WM_PROTOCOLS", True);
    close_event.xclient.format = 32;
    close_event.xclient.data.l[0] = x11_->deleteMessage();
    close_event.xclient.data.l[1] = CurrentTime;

    XSendEvent(x11_->display(), window_handle_, False, NoEventMask, &close_event);
    XFlush(x11_->display());
  }

  bool WindowX11::isShowing() const {
    X11Connection::DisplayLock lock(x11_);
    XWindowAttributes attributes;
    if (XGetWindowAttributes(x11_->display(), window_handle_, &attributes) == 0)
      return false;
    if (attributes.map_state == IsViewable)
      return true;

    Atom wm_state = XInternAtom(x11_->display(), "WM_STATE", False);
    Atom actual_type;
    int actual_format = 0;
    unsigned long num_items = 0, bytes_after = 0;
    unsigned char* state = nullptr;
    XGetWindowProperty(x11_->display(), window_handle_, wm_state, 0, 1, False, wm_state,
                       &actual_type, &actual_format, &num_items, &bytes_after, &state);
    bool iconic = state && num_items && reinterpret_cast<long*>(state)[0] == IconicState;
    if (state)
      XFree(state);
    return iconic;
  }

  bool WindowX11::isClosed() const {
    return NativeWindowLookup::instance().findWindow(window_handle_) != this;
  }

  void WindowX11::setWindowTitle(const std::string& title) {
    X11Connection::DisplayLock lock(x11_);
    setWindowName(x11_, window_handle_, title);
  }

  void WindowX11::setAlwaysOnTop(bool on_top) {
    if (parent_handle_)
      return;

    X11Connection::DisplayLock lock(x11_);
    Display* display = x11_->display();
    Atom wm_state = XInternAtom(display, "_NET_WM_STATE", False);
    Atom wm_state_above = XInternAtom(display, "_NET_WM_STATE_ABOVE", False);

    if (isShowing()) {
      XEvent event = {};
      event.type = ClientMessage;
      event.xclient.window = window_handle_;
      event.xclient.message_type = wm_state;
      event.xclient.format = 32;
      event.xclient.data.l[0] = on_top ? 1 : 0;
      event.xclient.data.l[1] = wm_state_above;
      event.xclient.data.l[3] = 1;
      XSendEvent(display, x11_->rootWindow(), False,
                 SubstructureRedirectMask | SubstructureNotifyMask, &event);
    }
    else {
      std::vector<Atom> states;
      Atom type = None;
      int format = 0;
      unsigned long count = 0, remaining = 0;
      unsigned char* data = nullptr;
      if (XGetWindowProperty(display, window_handle_, wm_state, 0, 64, False, XA_ATOM, &type,
                             &format, &count, &remaining, &data) == Success &&
          data) {
        Atom* atoms = reinterpret_cast<Atom*>(data);
        for (unsigned long i = 0; i < count; ++i) {

          if (atoms[i] != wm_state_above)
            states.push_back(atoms[i]);
        }
        XFree(data);
      }
      if (on_top)
        states.push_back(wm_state_above);
      XChangeProperty(display, window_handle_, wm_state, XA_ATOM, 32, PropModeReplace,
                      (unsigned char*)states.data(), states.size());
    }

    XFlush(display);

  }

  IPoint WindowX11::maxWindowDimensions() const {
    MonitorInfo monitor_info = activeMonitorInfo();
    return { monitor_info.bounds.width(), monitor_info.bounds.height() };
  }

  void WindowX11::selectKeyEvents(bool on) {
    if (!key_grab_ || x11_ == nullptr || x11_->display() == nullptr)
      return;
    X11Connection::DisplayLock lock(x11_);
    XSelectInput(x11_->display(), window_handle_,
                 on ? kEventMask : (kEventMask & ~(KeyPressMask | KeyReleaseMask)));
    XFlush(x11_->display());
  }

  bool WindowX11::isLockKey(KeySym keysym) {
    return keysym == XK_Caps_Lock || keysym == XK_Shift_Lock || keysym == XK_Num_Lock || keysym == XK_Scroll_Lock;
  }

  bool WindowX11::textEntryOwnsUnnamedKey(KeySym keysym, int modifier_state) const {
    if (IsModifierKey(keysym))
      return false;
    if (modifier_state & (kModifierRegCtrl | kModifierAlt))
      return false;
    return hasActiveTextEntry();
  }

  bool grabKeyboardForWindow(void* native_handle) {
    WindowX11* window = NativeWindowLookup::instance().findWindow((::Window)native_handle);
    if (window == nullptr || window->x11Connection() == nullptr || window->x11Connection()->display() == nullptr)
      return false;
    X11Connection::DisplayLock lock(window->x11Connection());
    ::Display* display = window->x11Connection()->display();
    int result = XGrabKeyboard(display, (::Window)native_handle, False, GrabModeAsync, GrabModeAsync,
                               CurrentTime);
    XSync(display, False);
    window->setKeyboardGrabbed(result == GrabSuccess);
    // A claim wants the keys whatever the grab answered: a refused grab leaves the focus the only claim, and a key to a focused
    // window that selects none goes on up to the host.
    window->selectKeyEvents(true);
    return result == GrabSuccess;
  }

  void releaseKeyboardForWindow(void* native_handle, bool report_focus_lost) {
    WindowX11* window = NativeWindowLookup::instance().findWindow((::Window)native_handle);
    if (window == nullptr || window->x11Connection() == nullptr || window->x11Connection()->display() == nullptr)
      return;
    bool focus_elsewhere = false;
    {
      X11Connection::DisplayLock lock(window->x11Connection());
      ::Display* display = window->x11Connection()->display();
      XUngrabKeyboard(display, CurrentTime);
      XSync(display, False);
      ::Window focus = 0;
      int revert = 0;
      XGetInputFocus(display, &focus, &revert);
      focus_elsewhere = focus != (::Window)native_handle;
    }
    window->setKeyboardGrabbed(false);
    window->selectKeyEvents(false);
    if (report_focus_lost && focus_elsewhere)
      window->handleFocusLost();
  }

}
#endif
