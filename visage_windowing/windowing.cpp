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

#include "windowing.h"

#include "visage_utils/thread_utils.h"
#include "visage_utils/time_utils.h"

#include <cctype>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <string>
namespace visage {
  namespace {
    DragDropTrace g_drag_drop_trace = nullptr;
    void* g_drag_drop_trace_context = nullptr;
  }

  void setDragDropTrace(DragDropTrace trace, void* context) {
    g_drag_drop_trace = trace;
    g_drag_drop_trace_context = context;
  }

  void traceDragDrop(const char* line) {
    if (g_drag_drop_trace)
      g_drag_drop_trace(g_drag_drop_trace_context, line);
  }

  bool dragDropTraced() {
    return g_drag_drop_trace != nullptr;
  }

  namespace {
    bool g_xfixes_disabled_for_test = false;
  }
  namespace {
    double g_catcher_timeout_seconds = 20.0;
  }
  namespace {
    int g_catchers_created = 0;
  }
  bool catcherDisabledByEnvironment() {
    return std::getenv(kCatcherOffVariable) != nullptr;
  }
  int catchersCreatedForTest() {
    return g_catchers_created;
  }
  void noteCatcherCreated() {
    ++g_catchers_created;
  }

  void setCatcherTimeoutForTest(double seconds) {
    g_catcher_timeout_seconds = seconds;
  }
  double catcherTimeoutSeconds() {
    return g_catcher_timeout_seconds;
  }

  void setXFixesDisabledForTest(bool disabled) {
    g_xfixes_disabled_for_test = disabled;
  }
  bool xfixesDisabledForTest() {
    return g_xfixes_disabled_for_test;
  }

  std::string fileUriToPath(const std::string& uri, const std::string& thisHost, std::string* refusal) {
    if (refusal)
      refusal->clear();
    if (uri.compare(0, 5, "file:") != 0)
      return uri;
    std::string rest = uri.substr(5);
    if (rest.compare(0, 2, "//") == 0) { // an authority: empty, localhost, or this host
      const size_t slash = rest.find('/', 2);
      const std::string host = rest.substr(2, slash == std::string::npos ? std::string::npos : slash - 2);
      if (!host.empty() && host != "localhost" && host != thisHost) {
        if (refusal)
          *refusal = "a file on another host (" + host + ")";
        return {};
      }
      rest = slash == std::string::npos ? std::string() : rest.substr(slash);
    }
    std::string path;
    for (size_t i = 0; i < rest.size(); ++i) {
      if (rest[i] == '%' && i + 2 < rest.size() && std::isxdigit(static_cast<unsigned char>(rest[i + 1])) &&
          std::isxdigit(static_cast<unsigned char>(rest[i + 2]))) {
        path += static_cast<char>(std::stoi(rest.substr(i + 1, 2), nullptr, 16));
        i += 2;
      }
      else
        path += rest[i];
    }
    return path;
  }

  bool pidIsSelfOrAncestor(int pid, int self, const std::function<int(int)>& parentOf, int limit) {
    if (pid <= 0)
      return false;
    int at = self;
    for (int step = 0; step <= limit && at > 0; ++step) {
      if (at == pid)
        return true;
      const int up = parentOf ? parentOf(at) : 0;
      if (up == at)
        return false;
      at = up;
    }
    return false;
  }

  int parentPidFromProc(int pid, const char* procRoot) {
    if (pid <= 0 || procRoot == nullptr)
      return 0;
    std::string path = std::string(procRoot) + "/" + std::to_string(pid) + "/status";
    FILE* file = std::fopen(path.c_str(), "r");
    if (file == nullptr)
      return 0;
    char line[256];
    int parent = 0;
    while (std::fgets(line, sizeof line, file) != nullptr) {
      if (std::strncmp(line, "PPid:", 5) == 0) {
        parent = std::atoi(line + 5);
        break;
      }
    }
    std::fclose(file);
    return parent;
  }

  Window::Window() {
    Thread::setAsMainThread();
  }

  Window::Window(int width, int height) : client_width_(width), client_height_(height) {
    Thread::setAsMainThread();
  }

  void Window::handleFocusLost() {
    setMouseRelativeMode(false);
    if (event_handler_)
      event_handler_->handleFocusLost();
  }

  void Window::handleFocusGained() {
    if (event_handler_)
      event_handler_->handleFocusGained();
  }

  void Window::handleResized(int width, int height) {
    VISAGE_ASSERT(width >= 0 && height >= 0);
    client_width_ = width;
    client_height_ = height;
    if (event_handler_)
      event_handler_->handleResized(width, height);
  }

  void Window::handleExposed(int x, int y, int width, int height) {
    if (event_handler_)
      event_handler_->handleExposed(x, y, width, height);
  }

  void Window::handleAdjustResize(int* width, int* height, bool horizontal_resize, bool vertical_resize) {
    if (event_handler_)
      event_handler_->handleAdjustResize(width, height, horizontal_resize, vertical_resize);
  }

  void Window::handleWindowShown() {
    if (event_handler_)
      return event_handler_->handleWindowShown();
  }

  void Window::handleWindowHidden() {
    if (event_handler_)
      return event_handler_->handleWindowHidden();
  }

  bool Window::handleCloseRequested() {
    if (event_handler_)
      return event_handler_->handleCloseRequested();
    return true;
  }

  bool Window::handleKeyDown(KeyCode key_code, int modifiers, bool repeat) {
    if (event_handler_ == nullptr)
      return false;

    return event_handler_->handleKeyDown(key_code, modifiers, repeat);
  }

  bool Window::handleKeyUp(KeyCode key_code, int modifiers) {
    if (event_handler_ == nullptr)
      return false;

    return event_handler_->handleKeyUp(key_code, modifiers);
  }

  bool Window::handleTextInput(const std::string& text) {
    if (event_handler_ == nullptr)
      return false;

    return event_handler_->handleTextInput(text);
  }

  void Window::setWindowSize(int width, int height) {
    setNativeWindowSize(std::round(width * dpi_scale_), std::round(height * dpi_scale_));
  }

  void Window::setNativeWindowSize(int width, int height) {
    handleResized(width, height);
    windowContentsResized(width, height);
  }

  void Window::setInternalWindowSize(int width, int height) {
    if (width == client_width_ && height == client_height_)
      return;

    client_width_ = width;
    client_height_ = height;
    windowContentsResized(client_width_, client_height_);
  }

  bool Window::hasActiveTextEntry() const {
    if (event_handler_ == nullptr)
      return false;

    return event_handler_->hasActiveTextEntry();
  }

  bool Window::handleFileDrag(int x, int y, const std::vector<std::string>& files) {
    if (files.empty() || event_handler_ == nullptr)
      return false;

    return event_handler_->handleFileDrag(x, y, files);
  }

  void Window::handleFileDragLeave() {
    if (event_handler_)
      event_handler_->handleFileDragLeave();
  }

  bool Window::handleFileDrop(int x, int y, const std::vector<std::string>& files) {
    if (files.empty() || event_handler_ == nullptr)
      return false;

    return event_handler_->handleFileDrop(x, y, files);
  }

  HitTestResult Window::handleHitTest(int x, int y) {
    if (event_handler_ == nullptr)
      return HitTestResult::Client;

    return event_handler_->handleHitTest(x, y);
  }

  HitTestResult Window::currentHitTest() const {
    if (event_handler_ == nullptr)
      return HitTestResult::Client;

    return event_handler_->currentHitTest();
  }

  void Window::handleMouseMove(int x, int y, int button_state, int modifiers) {
    if (event_handler_ == nullptr)
      return;

    event_handler_->handleMouseMove(x, y, button_state, modifiers);

    if (!mouseRelativeMode())
      last_window_mouse_position_ = { x, y };
  }

  void Window::handleMouseDown(MouseButton button_id, int x, int y, int button_state, int modifiers) {
    if (event_handler_ == nullptr)
      return;

    setMouseRelativeMode(false);
    long long current_ms = time::milliseconds();
    long long delta_ms = current_ms - mouse_repeat_clicks_.last_click_ms;
    IPoint delta = IPoint(x, y) - mouse_repeat_clicks_.first_click_position;
    float max_distance = kDoubleClickDistance * dpi_scale_;
    bool same_place = std::abs(delta.x) <= max_distance && std::abs(delta.y) <= max_distance;
    if (delta_ms > 0 && delta_ms < doubleClickSpeed() && same_place &&
        button_id == mouse_repeat_clicks_.last_button)
      mouse_repeat_clicks_.click_count++;
    else {
      mouse_repeat_clicks_.click_count = 1;
      mouse_repeat_clicks_.first_click_position = { x, y };
    }
    mouse_repeat_clicks_.last_click_ms = current_ms;
    mouse_repeat_clicks_.last_button = button_id;
    event_handler_->handleMouseDown(button_id, x, y, button_state, modifiers,
                                    mouse_repeat_clicks_.click_count);
  }

  void Window::handleMouseUp(MouseButton button_id, int x, int y, int button_state, int modifiers) {
    if (event_handler_ == nullptr)
      return;

    event_handler_->handleMouseUp(button_id, x, y, button_state, modifiers, mouse_repeat_clicks_.click_count);
  }

  void Window::handleMouseEnter(int x, int y) {
    last_window_mouse_position_ = { x, y };
    if (event_handler_)
      event_handler_->handleMouseEnter(x, y);
  }

  void Window::handleMouseLeave(int button_state, int modifiers) {
    if (event_handler_) {
      event_handler_->handleMouseLeave(last_window_mouse_position_.x, last_window_mouse_position_.y,
                                       button_state, modifiers);
    }
  }

  void Window::handleMouseWheel(float delta_x, float delta_y, float precise_x, float precise_y,
                                int x, int y, int button_state, int modifiers, bool momentum) {
    if (event_handler_)
      event_handler_->handleMouseWheel(delta_x, delta_y, precise_x, precise_y, x, y, button_state,
                                       modifiers, momentum);
  }

  void Window::handleMouseWheel(float delta_x, float delta_y, int x, int y, int button_state,
                                int modifiers, bool momentum) {
    handleMouseWheel(delta_x, delta_y, delta_x, delta_y, x, y, button_state, modifiers, momentum);
  }

  bool Window::isDragDropSource() const {
    if (event_handler_ == nullptr)
      return false;

    return event_handler_->isDragDropSource();
  }

  std::string Window::startDragDropSource() {
    if (event_handler_ == nullptr)
      return {};

    return event_handler_->startDragDropSource();
  }

  void Window::cleanupDragDropSource() {
    if (event_handler_)
      event_handler_->cleanupDragDropSource();
  }

  int Window::double_click_speed_ = 500;

  int doubleClickSpeed() {
    return Window::doubleClickSpeed();
  }

  void setDoubleClickSpeed(int ms) {
    Window::setDoubleClickSpeed(ms);
  }
}