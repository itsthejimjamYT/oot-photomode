#include "Hotsample.h"

#include "Log.h"

#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>

namespace pm
{
	namespace
	{
		// Window changes send messages to the window's thread and wait for it. Called from a present (render thread,
		// holding the present lock) while the window's thread may be waiting for that lock (a Vulkan swapchain being
		// recreated on resize, e.g. Bevy / wgpu): run them on this worker instead, in order.
		void RunOnWorker(std::function<void()> fn)
		{
			static std::mutex                        m;
			static std::condition_variable           cv;
			static std::deque<std::function<void()>> q;
			static bool                              started = false;
			{
				std::scoped_lock l(m);
				q.push_back(std::move(fn));
				if (!started) {
					started = true;
					std::thread([] {
						for (;;) {
							std::function<void()> job;
							{
								std::unique_lock l2(m);
								cv.wait(l2, [] { return !q.empty(); });
								job = std::move(q.front());
								q.pop_front();
							}
							job();
						}
					}).detach();
				}
			}
			cv.notify_one();
		}

		void OnWindowThread(HWND wnd, std::function<void()> fn)
		{
			if (GetWindowThreadProcessId(wnd, nullptr) == GetCurrentThreadId()) fn();  // the window's own thread: no waiting
			else RunOnWorker(std::move(fn));
		}
	}

	bool Hotsampler::Begin(HWND a_wnd, int a_w, int a_h)
	{
		if (_active || !a_wnd || a_w < 64 || a_h < 64) return false;
		_wnd = a_wnd;
		_style = GetWindowLongPtrW(a_wnd, GWL_STYLE);
		_exStyle = GetWindowLongPtrW(a_wnd, GWL_EXSTYLE);
		GetWindowRect(a_wnd, &_rect);
		_w = a_w;
		_h = a_h;
		_active = true;  // before SetWindowPos so WM_GETMINMAXINFO lets the size through

		// borderless, so the client area is exactly w x h
		const LONG_PTR style = (_style & ~(WS_CAPTION | WS_THICKFRAME | WS_MAXIMIZE)) | WS_POPUP;
		OnWindowThread(a_wnd, [a_wnd, a_w, a_h, style] {
			SetWindowLongPtrW(a_wnd, GWL_STYLE, style);
			SetWindowPos(a_wnd, nullptr, 0, 0, a_w, a_h, SWP_NOZORDER | SWP_FRAMECHANGED | SWP_NOACTIVATE);
			RECT rc{};
			GetClientRect(a_wnd, &rc);
			log::Info("hotsample: asked {}x{}, client is now {}x{}", a_w, a_h, rc.right, rc.bottom);
		});
		return true;
	}

	bool Hotsampler::Resize(int a_w, int a_h)
	{
		if (!_active || a_w < 64 || a_h < 64) return false;
		_w = a_w;
		_h = a_h;
		const HWND wnd = _wnd;
		OnWindowThread(wnd, [wnd, a_w, a_h] { SetWindowPos(wnd, nullptr, 0, 0, a_w, a_h, SWP_NOZORDER | SWP_NOACTIVATE); });
		return true;
	}

	void Hotsampler::End()
	{
		if (!_active) return;
		_active = false;
		const HWND     wnd = _wnd;
		const LONG_PTR style = _style, ex = _exStyle;
		const RECT     r = _rect;
		OnWindowThread(wnd, [wnd, style, ex, r] {
			SetWindowLongPtrW(wnd, GWL_STYLE, style);
			SetWindowLongPtrW(wnd, GWL_EXSTYLE, ex);
			SetWindowPos(wnd, nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_NOZORDER | SWP_FRAMECHANGED | SWP_NOACTIVATE);
			log::Info("hotsample: window restored");
		});
	}

	bool Hotsampler::HandleMessage(HWND, UINT a_msg, WPARAM, LPARAM a_lp, LRESULT& a_result) const
	{
		if (!_active) return false;
		if (a_msg == WM_GETMINMAXINFO) {
			// Windows normally clamps windows to the desktop size; allow our hotsample size.
			auto* mmi = reinterpret_cast<MINMAXINFO*>(a_lp);
			mmi->ptMaxTrackSize = { _w + 64, _h + 64 };
			mmi->ptMaxSize = { _w + 64, _h + 64 };
			a_result = 0;
			return true;
		}
		return false;
	}
}
