// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <windowsx.h>
#include "win32_window.hpp"
#include "window_input.hpp"
#include <algorithm>
#include <chrono>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <locale>
#include <set>
#include <sstream>
#include <stdexcept>
#include <utility>
#include <vector>

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

namespace selenis {
namespace {
constexpr window_input::Position outside_pointer{-1, -1, false, -1, -1};
constexpr auto window_frame_interval = std::chrono::microseconds(16667);
// Match the observed Rev3063 sampling window while the primary button is held.
constexpr auto pressed_mouse_frame_interval = std::chrono::milliseconds(6);

bool primary_mouse_button_down() noexcept {
    const auto key = GetSystemMetrics(SM_SWAPBUTTON) ? VK_RBUTTON : VK_LBUTTON;
    return (GetAsyncKeyState(key) & 0x8000) != 0;
}

void enable_dpi_awareness() noexcept {
    if (const auto user32 = GetModuleHandleW(L"user32.dll")) {
        using SetProcessDpiAwarenessContextFn = BOOL(WINAPI*)(HANDLE);
        if (const auto set_context = reinterpret_cast<SetProcessDpiAwarenessContextFn>(
                GetProcAddress(user32, "SetProcessDpiAwarenessContext"))) {
            if (set_context(reinterpret_cast<HANDLE>(static_cast<LONG_PTR>(-4)))) return;
        }
        using SetProcessDPIAwareFn = BOOL(WINAPI*)();
        if (const auto set_aware = reinterpret_cast<SetProcessDPIAwareFn>(
                GetProcAddress(user32, "SetProcessDPIAware"))) {
            set_aware();
        }
    }
}
std::wstring wide(std::string_view value) {
    if (value.empty()) return {};
    const auto size = MultiByteToWideChar(CP_UTF8, 0, value.data(),
        static_cast<int>(value.size()), nullptr, 0);
    if (!size) throw std::invalid_argument("window text must be UTF-8");
    std::wstring result(static_cast<std::size_t>(size), L'\0');
    if (!MultiByteToWideChar(CP_UTF8, 0, value.data(),
        static_cast<int>(value.size()), result.data(), size))
        throw std::runtime_error("window text conversion failed");
    return result;
}
class Window {
public:
    Window(unsigned width, unsigned height, bool side_cut, std::string_view entry, WindowCallbacks callbacks)
        : width_(width), height_(height), side_cut_(side_cut), callbacks_(std::move(callbacks)),
          title_(L"Selenis \u2013 " + wide(entry)) {
        enable_dpi_awareness();
        WNDCLASSW wc{};
        wc.lpfnWndProc = dispatch;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
        wc.lpszClassName = L"SelenisDebugWindow";
        if (!RegisterClassW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
            throw std::runtime_error("window class registration failed");
        RECT rect{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
        if (!AdjustWindowRectEx(&rect, WS_OVERLAPPEDWINDOW, FALSE, 0))
            throw std::runtime_error("window extent calculation failed");
        hwnd_ = CreateWindowExW(0, wc.lpszClassName, title_.c_str(), WS_OVERLAPPEDWINDOW,
            CW_USEDEFAULT, CW_USEDEFAULT, rect.right-rect.left, rect.bottom-rect.top,
            nullptr, nullptr, wc.hInstance, this);
        if (!hwnd_) throw std::runtime_error("window creation failed");
        timer_ = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (!timer_) timer_ = CreateWaitableTimerW(nullptr, FALSE, nullptr);
        if (!timer_) {
            DestroyWindow(hwnd_); hwnd_ = nullptr;
            throw std::runtime_error("window pacing timer creation failed");
        }
    }
    ~Window() {
        if (callbacks_.set_capture_source) callbacks_.set_capture_source({});
        if (back_dc_) {
            if (old_bitmap_) SelectObject(back_dc_, old_bitmap_);
            if (back_bitmap_) DeleteObject(back_bitmap_);
            DeleteDC(back_dc_);
        }
        if (timer_) CloseHandle(timer_);
        if (hwnd_ && IsWindow(hwnd_)) DestroyWindow(hwnd_);
    }
    int run() {
        if (callbacks_.set_capture_source)
            callbacks_.set_capture_source([this](RenderLimits limits) { return capture_frame(limits); });
        ShowWindow(hwnd_, SW_SHOW);
        UpdateWindow(hwnd_);
        using Clock = std::chrono::steady_clock;
        auto previous = Clock::now(), next = previous, stats_start = previous;
        std::uint64_t count = 0, tick_sum = 0, render_sum = 0, convert_sum = 0, present_sum = 0;
        std::uint64_t tick_max = 0, render_max = 0, convert_max = 0, present_max = 0;
        const auto micros = [](Clock::time_point start) {
            return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                Clock::now()-start).count());
        };
        bool quit = false;
        while (!quit) {
            drain(quit);
            if (quit) break;
            const auto now = Clock::now();
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now-previous).count();
            previous = now;
            bool sample_held_mouse = false;
            if (callbacks_.first_error().empty()) {
                try {
                    const auto tick_start = Clock::now();
                    sample_held_mouse = sample_mouse();
                    callbacks_.tick(static_cast<unsigned>(std::clamp<std::int64_t>(elapsed, 1, 100)));
                    const auto tick_us = micros(tick_start);
                    const auto dialog = callbacks_.dialog();
                    if (dialog && callbacks_.first_error().empty()) {
                        if (dialog->textfield) {
                            const auto flags = dialog->varname ? MB_OKCANCEL : MB_OK;
                            const auto prompt = wide(dialog->title) + L"\n\n" + wide(dialog->message);
                            const auto result = MessageBoxW(hwnd_, prompt.c_str(),
                                wide(dialog->title).c_str(), flags | MB_ICONINFORMATION);
                            if (!result) throw std::runtime_error("window dialog failed");
                            callbacks_.complete_dialog(dialog->token, result == IDOK,
                                result == IDOK ? dialog->message : std::string{});
                        } else {
                            const auto flags = dialog->varname ? MB_OKCANCEL : MB_OK;
                            const auto result = MessageBoxW(hwnd_, wide(dialog->message).c_str(),
                                wide(dialog->title).c_str(), flags | MB_ICONINFORMATION);
                            if (!result) throw std::runtime_error("window dialog failed");
                            callbacks_.complete_dialog(dialog->token, result == IDOK, {});
                        }
                    }
                    const auto render_start = Clock::now();
                    bool presented_frame = false;
                    std::uint64_t render_us = 0, convert_us = 0, present_us = 0;
                    if (callbacks_.render_and_present && viewport_) {
                        if (callbacks_.render_and_present(hwnd_, *viewport_)) {
                            render_us = micros(render_start);
                            gpu_presented_ = true;
                            presented_frame = true;
                        }
                    }
                    if (!presented_frame && viewport_) {
                        auto frame = callbacks_.render();
                        render_us = micros(render_start);
                        if (frame) {
                            gpu_presented_ = false;
                            if (back_width_ != client_width_ || back_height_ != client_height_)
                                allocate_gdi_buffer(client_width_, client_height_);
                            const auto convert_start = Clock::now();
                            convert(*frame);
                            convert_us = micros(convert_start);
                            const auto present_start = Clock::now();
                            present();
                            if (callbacks_.presented) callbacks_.presented();
                            software_viewport_ = *viewport_;
                            present_us = micros(present_start);
                            presented_frame = true;
                        }
                    }
                    if (presented_frame) {
                        ++count;
                        tick_sum += tick_us; render_sum += render_us;
                        convert_sum += convert_us; present_sum += present_us;
                        tick_max = std::max(tick_max,tick_us); render_max = std::max(render_max,render_us);
                        convert_max = std::max(convert_max,convert_us); present_max = std::max(present_max,present_us);
                        const auto seconds = std::chrono::duration<double>(Clock::now()-stats_start).count();
                        if (seconds >= 1.0) {
                            std::ostringstream stats;
                            stats.imbue(std::locale::classic());
                            stats << std::fixed << std::setprecision(1)
                                  << "fps " << count/seconds << " | tick " << tick_sum/double(count)/1000
                                  << " | render " << render_sum/double(count)/1000
                                  << " | convert " << convert_sum/double(count)/1000
                                  << " | present " << present_sum/double(count)/1000 << " ms"
                                  << " | max tick " << tick_max/1000.0 << " render " << render_max/1000.0
                                  << " convert " << convert_max/1000.0 << " present " << present_max/1000.0 << " ms";
                            std::cerr << "window_timing " << stats.str() << '\n';
                            SetWindowTextW(hwnd_, (title_ + L" | " + wide(stats.str())).c_str());
                            stats_start = Clock::now();
                            count = tick_sum = render_sum = convert_sum = present_sum = 0;
                            tick_max = render_max = convert_max = present_max = 0;
                        }
                    }
                } catch (const std::exception& error) { callbacks_.fail(error.what()); }
            }
            const auto error = callbacks_.first_error();
            if (!error.empty() && !error_shown_) {
                error_shown_ = true;
                const auto text = wide(error);
                SetWindowTextW(hwnd_, (title_ + L" \u2013 " + text).c_str());
                MessageBoxW(hwnd_, text.c_str(), L"Selenis", MB_OK | MB_ICONERROR);
            }
            next += sample_held_mouse ? pressed_mouse_frame_interval : window_frame_interval;
            if (next < Clock::now()) next = Clock::now();
            while (!quit && Clock::now() < next) {
                const auto remaining = std::chrono::duration_cast<std::chrono::nanoseconds>(next-Clock::now()).count();
                LARGE_INTEGER due{};
                due.QuadPart = -std::max<std::int64_t>(1, (remaining+99)/100);
                if (!SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE))
                    throw std::runtime_error("window pacing timer failed");
                const auto wait = MsgWaitForMultipleObjectsEx(1, &timer_, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
                if (wait == WAIT_OBJECT_0) break;
                if (wait != WAIT_OBJECT_0+1) throw std::runtime_error("window message wait failed");
                // Drain the complete batch before polling the actual button.
                // Messages wake the sampler and never create input edges.
                if (drain(quit) && !quit && !error_shown_ && GetForegroundWindow() == hwnd_
                    && primary_mouse_button_down() != primary_down_) {
                    next = Clock::now();
                    break;
                }
            }
        }
        callbacks_.shutdown();
        return 0;
    }
private:
    static LRESULT CALLBACK dispatch(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
        auto* self = reinterpret_cast<Window*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (message == WM_NCCREATE) {
            self = static_cast<Window*>(reinterpret_cast<CREATESTRUCTW*>(lparam)->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            self->hwnd_ = hwnd;
        }
        if (!self) return DefWindowProcW(hwnd, message, wparam, lparam);
        try { return self->message(message, wparam, lparam); }
        catch (const std::exception& error) {
            try { self->callbacks_.fail(error.what()); } catch (...) {}
            return 0;
        } catch (...) {
            try { self->callbacks_.fail("unexpected window input failure"); } catch (...) {}
            return 0;
        }
    }
    bool drain(bool& quit) {
        MSG msg{};
        bool mouse_button_message = false;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) { quit = true; break; }
            if (msg.hwnd == hwnd_ && (msg.message == WM_LBUTTONDOWN || msg.message == WM_LBUTTONUP
                                      || msg.message == WM_RBUTTONDOWN || msg.message == WM_RBUTTONUP))
                mouse_button_message = true;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        return mouse_button_message;
    }
    bool sample_mouse() {
        // Physical mouse decisions use the sampled state after the message pump.
        const bool down = primary_mouse_button_down();
        auto position = outside_pointer;
        POINT client{};
        if (viewport_ && GetForegroundWindow() == hwnd_ && GetCursorPos(&client)
            && ScreenToClient(hwnd_, &client))
            position = window_input::stage_point(*viewport_, client.x, client.y);
        const auto state = window_input::primary_button_state(down, primary_down_, position.inside);
        std::optional<Point> pointer_update;
        if (!mouse_position_ || position.x != mouse_position_->x || position.y != mouse_position_->y
            || down != primary_down_) {
            pointer_update = Point{position.x, position.y};
            mouse_position_ = pointer_update;
        }
        primary_down_ = down;
        callbacks_.primary_mouse(pointer_update, state);
        return state.down;
    }
    void secondary_mouse_button(unsigned key, bool down, LPARAM lparam) {
        if (down) {
            if (!viewport_ || held_button_ >= 0 || !window_input::stage_point(*viewport_,
                    GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)).inside) return;
            held_button_ = static_cast<int>(key);
            SetCapture(hwnd_);
        } else if (held_button_ != static_cast<int>(key)) return;
        callbacks_.key(key, down);
        if (!down) {
            held_button_ = -1;
            if (GetCapture() == hwnd_) ReleaseCapture();
        }
    }
    void cancel() {
        mouse_position_.reset(); held_button_ = -1; held_keys_.clear();
        callbacks_.cancel_input();
        if (GetCapture() == hwnd_) ReleaseCapture();
    }
    void fullscreen() {
        if (!fullscreen_) {
            placement_.length = sizeof(placement_);
            if (!GetWindowPlacement(hwnd_, &placement_)) throw std::runtime_error("window placement unavailable");
            MONITORINFO monitor{}; monitor.cbSize = sizeof(monitor);
            if (!GetMonitorInfoW(MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST), &monitor))
                throw std::runtime_error("window monitor unavailable");
            SetWindowLongPtrW(hwnd_, GWL_STYLE, WS_POPUP | WS_VISIBLE);
            SetWindowPos(hwnd_, HWND_TOP, monitor.rcMonitor.left, monitor.rcMonitor.top,
                monitor.rcMonitor.right-monitor.rcMonitor.left, monitor.rcMonitor.bottom-monitor.rcMonitor.top,
                SWP_FRAMECHANGED | SWP_NOOWNERZORDER);
            fullscreen_ = true;
        } else {
            SetWindowLongPtrW(hwnd_, GWL_STYLE, WS_OVERLAPPEDWINDOW | WS_VISIBLE);
            SetWindowPlacement(hwnd_, &placement_);
            SetWindowPos(hwnd_, nullptr, 0, 0, 0, 0,
                SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
            fullscreen_ = false;
        }
    }
    void resize_buffer(int width, int height) {
        client_width_ = width;
        client_height_ = height;
        if (width <= 0 || height <= 0) {
            viewport_.reset();
            return;
        }
        viewport_ = stage_viewport(width_, height_, static_cast<unsigned>(width),
                                  static_cast<unsigned>(height), side_cut_);
    }
    void allocate_gdi_buffer(int width, int height) {
        if (width <= 0 || height <= 0) return;
        HDC screen = GetDC(hwnd_);
        if (!screen) throw std::runtime_error("window device context unavailable");
        if (!back_dc_) back_dc_ = CreateCompatibleDC(screen);
        BITMAPINFO bitmap{};
        bitmap.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bitmap.bmiHeader.biWidth = width;
        bitmap.bmiHeader.biHeight = -height;
        bitmap.bmiHeader.biPlanes = 1; bitmap.bmiHeader.biBitCount = 32;
        bitmap.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        const auto candidate = back_dc_ ? CreateDIBSection(screen, &bitmap, DIB_RGB_COLORS, &bits, nullptr, 0) : nullptr;
        ReleaseDC(hwnd_, screen);
        if (!candidate || !bits) throw std::runtime_error("window back buffer allocation failed");
        const auto previous = SelectObject(back_dc_, candidate);
        if (!previous || previous == HGDI_ERROR) { DeleteObject(candidate); throw std::runtime_error("window back buffer selection failed"); }
        if (!old_bitmap_) old_bitmap_ = previous;
        if (back_bitmap_) DeleteObject(back_bitmap_);
        back_bitmap_ = candidate; back_bits_ = bits; back_width_ = width; back_height_ = height;
        software_viewport_.reset();
        PatBlt(back_dc_,0,0,width,height,BLACKNESS);
    }
    void convert(const PixelFrame& frame) {
        if (!back_bits_) return;
        const auto count = std::size_t(width_)*height_;
        if (frame.width != width_ || frame.height != height_ || frame.pixels.size() != count*4)
            throw std::runtime_error("window frame dimensions changed");
        const bool direct = back_width_ == int(width_) && back_height_ == int(height_);
        if (!direct) pixels_.resize(count);
        auto* destination = direct ? static_cast<std::uint32_t*>(back_bits_) : pixels_.data();
        for (std::size_t i=0; i<count; ++i) {
            std::uint32_t value;
            std::memcpy(&value,frame.pixels.data()+i*4,4);
            destination[i] = (value & 0xff00ff00u) | ((value >> 16) & 0xffu) | ((value & 0xffu) << 16);
        }
        if (direct) return;
        const auto bounds = window_input::pixel_bounds(*viewport_);
        PatBlt(back_dc_, 0, 0, back_width_, back_height_, BLACKNESS);
        BITMAPINFO bitmap{};
        bitmap.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bitmap.bmiHeader.biWidth = static_cast<LONG>(width_);
        bitmap.bmiHeader.biHeight = -static_cast<LONG>(height_);
        bitmap.bmiHeader.biPlanes = 1; bitmap.bmiHeader.biBitCount = 32;
        bitmap.bmiHeader.biCompression = BI_RGB;
        SetStretchBltMode(back_dc_, COLORONCOLOR);
        StretchDIBits(back_dc_,bounds.x,bounds.y,bounds.width,bounds.height,
            0,0,width_,height_,pixels_.data(),&bitmap,DIB_RGB_COLORS,SRCCOPY);
    }
    std::optional<StageFrameCapture> capture_frame(RenderLimits limits) const {
        if (gpu_presented_)
            return callbacks_.capture_gpu_frame ? callbacks_.capture_gpu_frame(limits) : std::nullopt;
        if (!software_viewport_ || !back_bits_) return {};
        const auto& view = *software_viewport_;
        validate_draw_list({view.surface_width, view.surface_height, {0,0,0,1}, {}}, limits);
        const auto size = std::size_t(view.surface_width) * view.surface_height * 4;
        StageFrameCapture captured{{view.surface_width, view.surface_height,
                                    std::vector<unsigned char>(size)}, view.anchor_x, view.anchor_y};
        const auto* pixels = static_cast<const unsigned char*>(back_bits_);
        for (std::size_t i = 0; i < size; i += 4) {
            captured.frame.pixels[i] = pixels[i + 2];
            captured.frame.pixels[i + 1] = pixels[i + 1];
            captured.frame.pixels[i + 2] = pixels[i];
            captured.frame.pixels[i + 3] = 255;
        }
        return captured;
    }
    bool paint(HDC dc) {
        return gpu_presented_ || !back_dc_ || !back_bitmap_
            || BitBlt(dc,0,0,back_width_,back_height_,back_dc_,0,0,SRCCOPY);
    }
    void present() {
        HDC dc = GetDC(hwnd_);
        if (!dc) throw std::runtime_error("window device context unavailable");
        const bool displayed = paint(dc);
        ReleaseDC(hwnd_,dc);
        if (!displayed) throw std::runtime_error("window frame blit failed");
    }
    LRESULT message(UINT msg, WPARAM wparam, LPARAM lparam) {
        switch (msg) {
        case WM_CLOSE: DestroyWindow(hwnd_); return 0;
        case WM_DESTROY: PostQuitMessage(0); return 0;
        case WM_SIZE: resize_buffer(LOWORD(lparam),HIWORD(lparam)); return 0;
        case WM_PAINT: {
            PAINTSTRUCT state{}; auto dc = BeginPaint(hwnd_, &state); paint(dc); EndPaint(hwnd_, &state); return 0;
        }
        case WM_PRINTCLIENT: paint(reinterpret_cast<HDC>(wparam)); return 0;
        case WM_ERASEBKGND: return 1;
        case WM_MBUTTONDOWN: secondary_mouse_button(144,true,lparam); return 0;
        case WM_MBUTTONUP: secondary_mouse_button(144,false,lparam); return 0;
        case WM_RBUTTONDOWN: secondary_mouse_button(139,true,lparam); return 0;
        case WM_RBUTTONUP: secondary_mouse_button(139,false,lparam); return 0;
        case WM_CAPTURECHANGED:
            if (held_button_ >= 0 && reinterpret_cast<HWND>(lparam) != hwnd_) cancel();
            return 0;
        case WM_KILLFOCUS: cancel(); return 0;
        case WM_SYSKEYDOWN:
            if (wparam == VK_RETURN && (lparam & (1LL << 29))) { fullscreen(); return 0; }
            return DefWindowProcW(hwnd_, msg, wparam, lparam);
        case WM_SYSCHAR: return 0;
        case WM_KEYDOWN:
            if (wparam == VK_ESCAPE && fullscreen_) { fullscreen(); return 0; }
            if (!(lparam & (1LL << 30))) {
                if (const auto key = window_input::key_code(static_cast<unsigned>(wparam)))
                    if (held_keys_.insert(*key).second) callbacks_.key(*key,true);
            }
            return 0;
        case WM_KEYUP:
            if (const auto key = window_input::key_code(static_cast<unsigned>(wparam)))
                if (held_keys_.erase(*key)) callbacks_.key(*key,false);
            return 0;
        default: return DefWindowProcW(hwnd_, msg, wparam, lparam);
        }
    }
    unsigned width_, height_;
    bool side_cut_;
    WindowCallbacks callbacks_;
    std::wstring title_;
    HWND hwnd_ = nullptr;
    HANDLE timer_ = nullptr;
    HDC back_dc_ = nullptr;
    HBITMAP back_bitmap_ = nullptr;
    HGDIOBJ old_bitmap_ = nullptr;
    void* back_bits_ = nullptr;
    int back_width_ = 0, back_height_ = 0;
    int client_width_ = 0, client_height_ = 0;
    bool gpu_presented_ = false;
    std::optional<StageViewport> viewport_, software_viewport_;
    std::vector<std::uint32_t> pixels_;
    std::optional<Point> mouse_position_;
    std::set<unsigned> held_keys_;
    int held_button_ = -1;
    bool primary_down_ = false;
    bool fullscreen_ = false, error_shown_ = false;
    WINDOWPLACEMENT placement_{};
};
}
int run_win32_window(unsigned width, unsigned height, bool side_cut,
                     std::string_view entry, WindowCallbacks callbacks) {
    Window window(width,height,side_cut,entry,std::move(callbacks));
    return window.run();
}
}
