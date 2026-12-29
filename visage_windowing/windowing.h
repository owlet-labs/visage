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

#pragma once

#include "visage_utils/defines.h"
#include "visage_utils/dimension.h"
#include "visage_utils/events.h"
#include "visage_utils/space.h"

#include <climits>
#include <cmath>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace visage {
  /// FEATHERS: A DRAG-AND-DROP TRACE. When set, a platform backend that speaks a drag protocol (X11's XDND) reports each step as one line: what a
  /// source offered, what this window answered, what data arrived. Called on the thread the window's events are handled on; `line` lives for the call.
  using DragDropTrace = void (*)(void* context, const char* line);
  void setDragDropTrace(DragDropTrace trace, void* context);
  /// Report one line through the trace, if one is set.
  void traceDragDrop(const char* line);
  bool dragDropTraced();
  /// FEATHERS: WHETHER `pid` IS `self` OR ONE OF ITS ANCESTORS, walking `parentOf` (a pid's parent, 0 or itself when there is none) up from
  /// `self`, at most `limit` steps. Pure: the caller hands in the reader (/proc/<pid>/status's PPid on Linux; a table in a test).
  bool pidIsSelfOrAncestor(int pid, int self, const std::function<int(int)>& parentOf, int limit = 64);
  /// FEATHERS: TEST ONLY: windows built while this is set act as if XFixes were missing (no owner watch, so the host's container is never
  /// marked: the safe side).
  void setXFixesDisabledForTest(bool disabled);
  /// FEATHERS: A DROPPED URI AS A LOCAL PATH (RFC 8089): `file:/path`, `file:///path`, `file://localhost/path` and `file://<thisHost>/path`,
  /// percent-decoded. A line that is not a `file:` URI is returned as it is (a plain path). A file URI naming another host is refused: "" is
  /// returned and `refusal` says why.
  std::string fileUriToPath(const std::string& uri, const std::string& thisHost, std::string* refusal = nullptr);
  /// FEATHERS: TEST ONLY: the longest the XDND catcher stays mapped, in seconds (20 outside a test).
  void setCatcherTimeoutForTest(double seconds);
  /// FEATHERS: THE CATCHER'S KILL SWITCH, no rebuild needed: with this environment variable set (to anything), no catcher window is ever
  /// created. Unset, the catcher is on. Read when an embedded window is built.
  inline constexpr const char* kCatcherOffVariable = "FEATHERS_XDND_CATCHER_OFF";
  bool catcherDisabledByEnvironment();
  /// FEATHERS: TEST ONLY: how many catcher windows this process has created.
  int catchersCreatedForTest();
  void noteCatcherCreated();
  double catcherTimeoutSeconds();
  bool xfixesDisabledForTest();
  /// FEATHERS: a pid's parent from /proc/<pid>/status (0 when it cannot be read). `procRoot` is "/proc" outside a test.
  int parentPidFromProc(int pid, const char* procRoot = "/proc");

  class Window {
  public:
    static constexpr float kDefaultDpi = 96.0f;

    enum class Decoration {
      Native,
      Client,
      Popup
    };

    enum class FrameButton {
      NoButton,
      Minimize,
      Maximize,
      Close
    };

    struct FrameDecoration {
      int width = 0;
      int height = 0;
      IBounds window;
      IBounds title_bar;
      IBounds minimize_button;
      IBounds maximize_button;
      IBounds close_button;
      float dpi_scale = 1.0f;
      float corner_radius = 0.0f;
      bool shadow = false;
      std::string title;
      std::string title_font;
      float title_font_size = 0.0f;
      unsigned int header_color = 0;
      unsigned int window_color = 0;
      unsigned int foreground_color = 0;
      unsigned int shade_color = 0;
      bool active = false;
      bool maximized = false;
      FrameButton hovered_button = FrameButton::NoButton;
      FrameButton pressed_button = FrameButton::NoButton;
    };

    static void setDoubleClickSpeed(int ms) { double_click_speed_ = ms; }
    static int doubleClickSpeed() { return double_click_speed_; }

    class EventHandler {
    public:
      virtual ~EventHandler() = default;

      virtual HitTestResult handleHitTest(int x, int y) = 0;
      virtual HitTestResult currentHitTest() const = 0;
      virtual void handleMouseMove(int x, int y, int button_state, int modifiers) = 0;
      virtual void handleMouseDown(MouseButton button_id, int x, int y, int button_state,
                                   int modifiers, int repeat_clicks) = 0;
      virtual void handleMouseUp(MouseButton button_id, int x, int y, int button_state,
                                 int modifiers, int repeat_clicks) = 0;
      virtual void handleMouseEnter(int x, int y) = 0;
      virtual void handleMouseLeave(int last_x, int last_y, int button_state, int modifiers) = 0;
      virtual void handleMouseWheel(float delta_x, float delta_y, float precise_x, float precise_y,
                                    int mouse_x, int mouse_y, int button_state, int modifiers,
                                    bool momentum) = 0;

      virtual bool handleKeyDown(KeyCode key_code, int modifiers, bool repeat) = 0;
      virtual bool handleKeyUp(KeyCode key_code, int modifiers) = 0;

      virtual bool handleTextInput(const std::string& text) = 0;
      virtual bool hasActiveTextEntry() = 0;

      virtual void handleFocusLost() = 0;
      virtual void handleFocusGained() = 0;
      virtual void handleAdjustResize(int* width, int* height, bool horizontal_resize,
                                      bool vertical_resize) { }
      virtual void handleResized(int width, int height) = 0;
      // Feathers (re-port of fork 4714c72): the window system says these pixels were lost.
      virtual void handleExposed(int x, int y, int width, int height) { }

      virtual void handleWindowShown() = 0;
      virtual void handleWindowHidden() = 0;
      virtual bool handleCloseRequested() = 0;

      virtual bool handleFileDrag(int x, int y, const std::vector<std::string>& files) = 0;
      virtual void handleFileDragLeave() = 0;
      virtual bool handleFileDrop(int x, int y, const std::vector<std::string>& files) = 0;

      virtual bool isDragDropSource() = 0;
      virtual std::string startDragDropSource() = 0;
      virtual void cleanupDragDropSource() = 0;
    };

    Window(const Window&) = delete;

    Window();
    Window(int width, int height);
    virtual ~Window() = default;

    virtual void runEventLoop() = 0;
    virtual void* nativeHandle() const = 0;
    virtual void* graphicsHandle() const { return nativeHandle(); }
    virtual void windowContentsResized(int width, int height) = 0;

    /// Feathers (re-port of fork a0bda04): moves a plugin-embedded window into a new parent
    /// container. Only backends with an embed path implement it; the default is a no-op.
    virtual void reparent(void* parent_handle) { (void)parent_handle; }
    /// Removes a plugin-embedded window from its parent container without destroying anything,
    /// so a host destroying the container cannot take the window's view with it.
    virtual void detachFromParent() { }

    virtual void* initWindow() const { return nullptr; }
    virtual void* globalDisplay() const { return nullptr; }
    virtual bool waylandDisplay() const { return false; }
    virtual void* frameDecorationHandle() const { return nullptr; }
    virtual void processPluginFdEvents() { }
    virtual int posixFd() const { return -1; }
    // Feathers: there is no renderer, so the window itself shows `text` (lines split on '\n') and takes
    // no input: nothing under it can be seen. Only X11 implements it.
    virtual void setFallbackText(const std::string& text) { (void)text; }

    virtual void show() = 0;
    virtual void showMaximized() = 0;
    virtual void hide() = 0;
    virtual void close() = 0;
    virtual bool isShowing() const = 0;
    virtual bool isClosed() const { return false; }
    virtual void setWindowTitle(const std::string& title) = 0;
    virtual void setFixedAspectRatio(bool fixed) { }
    virtual IPoint maxWindowDimensions() const = 0;
    virtual void setAlwaysOnTop(bool on_top) { }
    virtual void framePresented() { }
    virtual void setFrameRenderTime(double seconds) { }
    virtual void waitForFrame() { }
    virtual void setFrameWaiter(std::function<bool(int)> waiter) { }

    // Feathers: the keyboard modifiers held RIGHT NOW, as a kModifier* mask, read from the platform
    // rather than from an event, so a frame can poll a held modifier once a frame. Zero where a
    // platform has no implementation. (Re-port of fork 9d168ca onto v1.0.0.)
    virtual int modifierState() const { return 0; }
    // Feathers: whether modifierState() reads the platform at all. A backend without it answers zero,
    // which is indistinguishable from "nothing held"; a poller asks this first so a missing backend
    // leaves its event-fed state alone rather than clearing it every frame.
    virtual bool hasModifierState() const { return false; }

    // Feathers (re-port of fork a09e476): THE MACOS FRAME RATE CAP. The draw callback runs on the main
    // thread, and at 120 Hz a full-surface repaint every tick saturates it, so interactive controls lag;
    // 60 keeps ambient motion smooth at half the render load. The macOS backend caps both of its pacing
    // roads with it (the CADisplayLink on macOS 14+, the MTKView timer below that). Other backends do not
    // read it.
    static constexpr int kMaxFramesPerSecond = 60;

    void setDrawCallback(std::function<void(double)> callback) {
      draw_callback_ = std::move(callback);
    }

    void drawCallback(double time) const {
      if (draw_callback_) {
        std::function<void(double)> callback = draw_callback_;
        callback(time);
      }
    }

    void setFrameDecorationCallback(std::function<void(const FrameDecoration&)> callback) {
      frame_decoration_callback_ = std::move(callback);
      frameDecorationChanged();
    }

    void frameDecorationCallback(const FrameDecoration& decoration) const {
      if (frame_decoration_callback_) {
        std::function<void(const FrameDecoration&)> callback = frame_decoration_callback_;
        callback(decoration);
      }
    }

    virtual void frameDecorationChanged() { }
    bool hasFrameDecorationCallback() const { return frame_decoration_callback_ != nullptr; }

    bool isVisible() const { return visible_; }

    IPoint lastWindowMousePosition() const { return last_window_mouse_position_; }

    void setWindowSize(int width, int height);
    void setNativeWindowSize(int width, int height);
    void setInternalWindowSize(int width, int height);
    void setDpiScale(float scale) { dpi_scale_ = scale; }
    float dpiScale() const { return dpi_scale_; }

    // Feathers (re-port of fork 45970ce): A MULTIPLIER ON TOP OF THE DPI SCALE, for content that
    // should draw larger than the display asks. On macOS the dpi scale is the backing scale factor —
    // device pixels per point — and the platform code uses it for geometry and resets it whenever the
    // view changes window or display, so a UI scale written INTO it was overwritten and the window grew
    // while the content did not. The editor, its canvas and its event coordinates read `drawScale()`
    // instead. Default 1: every backend that never sets it behaves exactly as before.
    void setContentScale(float scale) { content_scale_ = scale; }
    float contentScale() const { return content_scale_; }
    float drawScale() const { return dpi_scale_ * content_scale_; }

    IPoint convertToNative(const Point& logical_point) const {
      return { static_cast<int>(std::round(logical_point.x * dpi_scale_)),
               static_cast<int>(std::round(logical_point.y * dpi_scale_)) };
    }
    Point convertToLogical(const IPoint& point) const {
      return { point.x / dpi_scale_, point.y / dpi_scale_ };
    }

    void setMouseRelativeMode(bool relative) { mouse_relative_mode_ = relative; }
    virtual bool mouseRelativeMode() const { return mouse_relative_mode_; }

    int clientWidth() const { return client_width_; }
    int clientHeight() const { return client_height_; }
    void setEventHandler(EventHandler* event_handler) { event_handler_ = event_handler; }
    void clearEventHandler() { event_handler_ = nullptr; }
    // Feathers: the getter v1.0.0 dropped; tests reach the handler through it.
    EventHandler* eventHandler() const { return event_handler_; }

    bool hasActiveTextEntry() const;

    HitTestResult handleHitTest(int x, int y);
    HitTestResult currentHitTest() const;
    void handleMouseMove(int x, int y, int button_state, int modifiers);
    void handleMouseDown(MouseButton button_id, int x, int y, int button_state, int modifiers);
    void handleMouseUp(MouseButton button_id, int x, int y, int button_state, int modifiers);
    void handleMouseEnter(int x, int y);
    void handleMouseLeave(int button_state, int modifiers);

    void handleMouseWheel(float delta_x, float delta_y, float precise_x, float precise_y, int x,
                          int y, int button_state, int modifiers, bool momentum = false);
    void handleMouseWheel(float delta_x, float delta_y, int x, int y, int button_state,
                          int modifiers, bool momentum = false);

    void handleFocusLost();
    void handleFocusGained();
    void handleResized(int width, int height);
    void handleExposed(int x, int y, int width, int height);
    void handleAdjustResize(int* width, int* height, bool horizontal_resize, bool vertical_resize);

    void handleWindowShown();
    void handleWindowHidden();
    bool handleCloseRequested();

    bool handleKeyDown(KeyCode key_code, int modifiers, bool repeat);
    bool handleKeyUp(KeyCode key_code, int modifiers);
    bool handleTextInput(const std::string& text);

    bool handleFileDrag(int x, int y, const std::vector<std::string>& files);
    void handleFileDragLeave();
    bool handleFileDrop(int x, int y, const std::vector<std::string>& files);

    bool isDragDropSource() const;
    std::string startDragDropSource();
    void cleanupDragDropSource();
    void setVisible(bool visible) { visible_ = visible; }

  private:
    static constexpr int kDoubleClickDistance = 2;
    static int double_click_speed_;

    struct RepeatClick {
      int click_count = 0;
      long long last_click_ms = 0;
      MouseButton last_button = kMouseButtonNone;
      IPoint first_click_position;
    };

    EventHandler* event_handler_ = nullptr;
    IPoint last_window_mouse_position_ = { 0, 0 };
    RepeatClick mouse_repeat_clicks_;

    std::function<void(double)> draw_callback_ = nullptr;
    std::function<void(const FrameDecoration&)> frame_decoration_callback_ = nullptr;
    float dpi_scale_ = 1.0f;
    float content_scale_ = 1.0f;
    bool visible_ = true;
    bool mouse_relative_mode_ = false;
    int client_width_ = 0;
    int client_height_ = 0;

    VISAGE_LEAK_CHECKER(Window)
  };

  void setCursorStyle(MouseCursor style);
  void setCursorVisible(bool visible);
  Point cursorPosition();
  void setCursorPosition(Point window_position);
  void setCursorScreenPosition(Point screen_position);
  bool isMobileDevice();
  void showMessageBox(std::string title, std::string message);
  std::string readClipboardText();
  void setClipboardText(const std::string& text);

  int doubleClickSpeed();
  void setDoubleClickSpeed(int ms);

  float defaultDpiScale();
  IBounds computeWindowBounds(const Dimension& x, const Dimension& y, const Dimension& width,
                              const Dimension& height);

  std::unique_ptr<Window> createWindow(const Dimension& x, const Dimension& y,
                                       const Dimension& width, const Dimension& height,
                                       Window::Decoration decoration_style = Window::Decoration::Native);
  std::unique_ptr<Window> createPluginWindow(const Dimension& width, const Dimension& height,
                                             void* parent_handle);

  inline std::unique_ptr<Window> createWindow(const Dimension& width, const Dimension& height,
                                              Window::Decoration decoration_style = Window::Decoration::Native) {
    return createWindow({}, {}, width, height, decoration_style);
  }

  inline IBounds computeWindowBounds(const Dimension& width, const Dimension& height) {
    return computeWindowBounds({}, {}, width, height);
  }

  void closeApplication();

#if defined(__linux__)
  // THE KEYBOARD FOR ONE WINDOW, ACTIVELY GRABBED (X11 only; Feathers' text entry). An embedding
  // host may hold the X input focus itself and forward only the keys it does not keep (Bitwig keeps
  // Space and others), so focusing our own window is not enough: the host takes the focus back. An
  // active grab delivers every key to the window whatever the focus, and only the connection that
  // owns the window can make it, since the grabbing client is the one that receives the keys.
  // Returns false when nothing was grabbed (no such window, not viewable, another client's grab).
  // X itself ends the grab if the window is unmapped or destroyed; releasing a window that has gone
  // or holds no grab does nothing.
  bool grabKeyboardForWindow(void* native_handle);
  // With report_focus_lost, a window whose X focus is elsewhere once the grab is gone is told it
  // lost the focus (the FocusOut it ignored while grabbed): the user clicked into another window.
  void releaseKeyboardForWindow(void* native_handle, bool report_focus_lost = false);
#endif
}
