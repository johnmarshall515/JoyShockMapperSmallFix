// Virtual keyboard and mouse for JoyShockMapper, through HIDMaestro.
//
// JsmHidHelper.exe (a separate program, started with HID_HELPER = ON) creates two plain virtual devices, a mouse
// and a keyboard, and loosens the permissions on their shared memory. JoyShockMapper then writes its own mouse and
// keyboard reports straight into that shared memory, so the helper is never in the input path. If the devices are
// not ready (helper not started yet, or closed) everything quietly falls back to SendInput.
//
// The shared-memory layout and the writing rules follow HIDMaestro's SharedMemoryIO.cs, through the FlexInput
// project's port of it (MIT license). A device's input section is a single slot holding only the LATEST report,
// so a second report written before the driver has read the first one would overwrite it and lose that movement
// or key press. To prevent that, a report is only written once the driver has acknowledged the previous one;
// anything that arrives sooner waits in a small queue (movement is merged) and goes out as soon as it can.

#ifdef _WIN32
#include "InputHelpers.h"
#include "VirtualHid.h"
#include <shellapi.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <thread>
#include <vector>

static bool hidHelperIsRunning();

// JSM's console is often minimized or hidden, so a message printed there goes unseen. Problems that stop the virtual
// keyboard and mouse from working are shown in a message box instead (on its own thread, so startup is not blocked).
static void showPopup(std::wstring text)
{
	std::thread([text]()
	  { MessageBoxW(nullptr, text.c_str(), L"JoyShockMapper", MB_OK | MB_ICONWARNING | MB_SETFOREGROUND | MB_TOPMOST); })
	  .detach();
}

namespace
{
	constexpr size_t INPUT_SIZE = 362;      // Global\HIDMaestroInput{i}
	constexpr size_t OFF_SEQ = 0;           // u32, odd while being written
	constexpr size_t OFF_SIZE = 4;          // u32, valid bytes in Data
	constexpr size_t OFF_DATA = 8;          // 256 bytes, report without report ID
	constexpr size_t OFF_GIP = 264;         // 14 bytes, Xbox companion only
	constexpr size_t LEN_GIP = 14;
	constexpr size_t OFF_EXT_SIZE = 278;    // u32, 0 = plain report
	constexpr size_t ACK_SIZE = 688;        // Global\HIDMaestroInputAck{i}
	constexpr size_t ACK_OFF_DELIVERED = 0; // u32, seq of the last delivered report
	constexpr size_t ACK_OFF_CAPS = 4;      // u32, bit 0 = driver acknowledges delivery

	struct Frame
	{
		uint8_t buttons = 0;
		int32_t dx = 0, dy = 0, wheel = 0;
		uint8_t kbd[8] = {};
		bool isKeyboard = false;
	};

	struct Device
	{
		HANDLE secMap = nullptr, event = nullptr, ackMap = nullptr, ackEvent = nullptr;
		uint8_t *view = nullptr;
		uint8_t *ackView = nullptr;
		uint32_t seq = 0;
		bool ackSupported = false;
		ULONGLONG lastWriteMs = 0;
		std::mutex lock;
		std::deque<Frame> queue;

		bool open(int index)
		{
			wchar_t name[96];
			swprintf(name, 96, L"Global\\HIDMaestroInput%d", index);
			secMap = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, name);
			if (!secMap) return false;
			view = (uint8_t *)MapViewOfFile(secMap, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, INPUT_SIZE);
			if (!view) return false;
			swprintf(name, 96, L"Global\\HIDMaestroInputEvent%d", index);
			event = OpenEventW(EVENT_MODIFY_STATE | SYNCHRONIZE, FALSE, name);
			if (!event) return false;

			// The delivery acknowledgement is optional: without it reports are simply spaced 1 ms apart.
			swprintf(name, 96, L"Global\\HIDMaestroInputAck%d", index);
			ackMap = OpenFileMappingW(FILE_MAP_READ, FALSE, name);
			if (ackMap)
				ackView = (uint8_t *)MapViewOfFile(ackMap, FILE_MAP_READ, 0, 0, ACK_SIZE);
			swprintf(name, 96, L"Global\\HIDMaestroInputAckEvent%d", index);
			ackEvent = OpenEventW(SYNCHRONIZE, FALSE, name);
			ackSupported = ackView && ackEvent && (readU32(ackView + ACK_OFF_CAPS) & 1) != 0;

			// Continue from the sequence number already in the section.
			uint32_t left = readU32(view + OFF_SEQ);
			seq = (left & 1) ? nextEven(left) : left;
			lastWriteMs = 0;
			return true;
		}

		void close()
		{
			if (view) UnmapViewOfFile(view);
			if (ackView) UnmapViewOfFile(ackView);
			for (HANDLE h : { secMap, event, ackMap, ackEvent })
				if (h) CloseHandle(h);
			secMap = event = ackMap = ackEvent = nullptr;
			view = ackView = nullptr;
			queue.clear();
		}

		static uint32_t readU32(const uint8_t *p) { return *(volatile const uint32_t *)p; }
		static uint32_t nextEven(uint32_t pending) { uint32_t n = pending + 1; return n == 0 ? 2 : n; }

		// Has the driver taken the report written last?
		bool canWrite()
		{
			if (ackSupported)
				return int32_t(readU32(ackView + ACK_OFF_DELIVERED) - seq) >= 0;
			return GetTickCount64() > lastWriteMs; // at most one report per millisecond
		}

		void publish(const uint8_t *data, uint32_t len)
		{
			uint32_t pending = seq + 1;
			InterlockedExchange((volatile LONG *)(view + OFF_SEQ), (LONG)pending); // odd: write in progress
			*(uint32_t *)(view + OFF_SIZE) = len;
			memcpy(view + OFF_DATA, data, len);
			memset(view + OFF_GIP, 0, LEN_GIP);
			*(uint32_t *)(view + OFF_EXT_SIZE) = 0; // plain report, never an extended one
			seq = nextEven(pending);
			InterlockedExchange((volatile LONG *)(view + OFF_SEQ), (LONG)seq); // even: finished
			SetEvent(event);
			lastWriteMs = GetTickCount64();
		}

		// Write queued reports while the driver keeps taking them. Caller holds the lock.
		void pump()
		{
			while (!queue.empty() && canWrite())
			{
				Frame &f = queue.front();
				if (f.isKeyboard)
				{
					publish(f.kbd, 8);
					queue.pop_front();
				}
				else
				{
					// X and Y are 16-bit in the report; send any excess in further reports.
					int32_t cx = std::clamp(f.dx, -32767, 32767), cy = std::clamp(f.dy, -32767, 32767);
					int32_t cw = std::clamp(f.wheel, -127, 127);
					uint8_t r[7] = { uint8_t(f.buttons & 0x1F), uint8_t(cx & 0xFF), uint8_t((cx >> 8) & 0xFF),
						uint8_t(cy & 0xFF), uint8_t((cy >> 8) & 0xFF), uint8_t(int8_t(cw)), 0 };
					publish(r, 7);
					f.dx -= cx;
					f.dy -= cy;
					f.wheel -= cw;
					if (f.dx == 0 && f.dy == 0 && f.wheel == 0)
						queue.pop_front();
				}
			}
		}
	};

	Device mouseDev, kbdDev;
	std::atomic<bool> enabled{ false }; // HID_HELPER is ON
	std::atomic<bool> ready{ false };   // devices opened, reports can be written
	std::atomic<bool> stopping{ false };
	std::thread initThread, writerThread;
	HANDLE wakeEvent = nullptr;
	std::mutex stateLock;
	uint8_t mouseButtons = 0;
	uint8_t kbdMods = 0;
	std::vector<uint8_t> kbdKeys;

	void kickWriter()
	{
		if (wakeEvent) SetEvent(wakeEvent);
	}

	// Retries the queued reports of a device that was still waiting for the driver, and notices if the helper
	// was closed (its devices are gone then, so reports would go nowhere: go back to SendInput).
	void writerLoop()
	{
		int idleTicks = 0;
		while (!stopping)
		{
			WaitForSingleObject(wakeEvent, 100);
			if (ready && ++idleTicks >= 10)
			{
				idleTicks = 0;
				if (!hidHelperIsRunning())
				{
					ready = false;
					std::cout << "JsmHidHelper was closed. Using SendInput. "
					             "Set HID_HELPER = OFF then ON to start it again.\n";
				}
			}
			for (Device *d : { &mouseDev, &kbdDev })
			{
				for (;;)
				{
					bool more;
					HANDLE wait = nullptr;
					{
						std::lock_guard<std::mutex> g(d->lock);
						if (!ready) break;
						d->pump();
						more = !d->queue.empty();
						wait = d->ackSupported ? d->ackEvent : nullptr;
					}
					if (!more || stopping) break;
					if (wait) WaitForSingleObject(wait, 1); else Sleep(1);
				}
			}
		}
	}

	void pushMouse(uint8_t buttons, int dx, int dy, int wheel, bool buttonChange)
	{
		std::lock_guard<std::mutex> g(mouseDev.lock);
		if (!buttonChange && !mouseDev.queue.empty() && !mouseDev.queue.back().isKeyboard &&
		  mouseDev.queue.back().buttons == buttons)
		{
			Frame &b = mouseDev.queue.back(); // still waiting: merge into it
			b.dx += dx;
			b.dy += dy;
			b.wheel += wheel;
		}
		else
		{
			Frame f;
			f.buttons = buttons;
			f.dx = dx;
			f.dy = dy;
			f.wheel = wheel;
			mouseDev.queue.push_back(f);
		}
		mouseDev.pump();
		if (!mouseDev.queue.empty()) kickWriter();
	}

	void pushKeyboard()
	{
		Frame f;
		f.isKeyboard = true;
		f.kbd[0] = kbdMods;
		for (size_t i = 0; i < kbdKeys.size() && i < 6; ++i)
			f.kbd[2 + i] = kbdKeys[i];
		std::lock_guard<std::mutex> g(kbdDev.lock);
		kbdDev.queue.push_back(f);
		kbdDev.pump();
		if (!kbdDev.queue.empty()) kickWriter();
	}

	void mouseMove(int dx, int dy)
	{
		std::lock_guard<std::mutex> g(stateLock);
		pushMouse(mouseButtons, dx, dy, 0, false);
	}

	void mouseButton(int index, bool down)
	{
		std::lock_guard<std::mutex> g(stateLock);
		uint8_t bit = uint8_t(1u << index);
		mouseButtons = down ? (mouseButtons | bit) : (mouseButtons & ~bit);
		pushMouse(mouseButtons, 0, 0, 0, true);
	}

	void mouseWheel(int detents)
	{
		std::lock_guard<std::mutex> g(stateLock);
		pushMouse(mouseButtons, 0, 0, detents, false);
	}

	void keyboardKey(uint8_t usage, bool down)
	{
		std::lock_guard<std::mutex> g(stateLock);
		if (usage >= 0xE0 && usage <= 0xE7)
		{
			uint8_t bit = uint8_t(1u << (usage - 0xE0));
			kbdMods = down ? (kbdMods | bit) : (kbdMods & ~bit);
		}
		else if (down)
		{
			if (std::find(kbdKeys.begin(), kbdKeys.end(), usage) == kbdKeys.end())
				kbdKeys.push_back(usage);
		}
		else
		{
			kbdKeys.erase(std::remove(kbdKeys.begin(), kbdKeys.end(), usage), kbdKeys.end());
		}
		pushKeyboard();
	}

	// Windows virtual-key code -> HID keyboard usage (Keyboard/Keypad page). 0 means "no mapping".
	uint8_t vkToHid(uint16_t vk)
	{
		if (vk >= 0x41 && vk <= 0x5A) return uint8_t(0x04 + (vk - 0x41));         // A-Z
		if (vk >= 0x31 && vk <= 0x39) return uint8_t(0x1E + (vk - 0x31));         // 1-9
		if (vk == 0x30) return 0x27;                                              // 0
		if (vk >= VK_F1 && vk <= VK_F12) return uint8_t(0x3A + (vk - VK_F1));     // F1-F12
		if (vk >= VK_F13 && vk <= VK_F24) return uint8_t(0x68 + (vk - VK_F13));   // F13-F24
		if (vk >= VK_NUMPAD1 && vk <= VK_NUMPAD9) return uint8_t(0x59 + (vk - VK_NUMPAD1));
		switch (vk)
		{
		case VK_RETURN: return 0x28;
		case VK_ESCAPE: return 0x29;
		case VK_BACK: return 0x2A;
		case VK_TAB: return 0x2B;
		case VK_SPACE: return 0x2C;
		case VK_OEM_MINUS: return 0x2D;
		case VK_OEM_PLUS: return 0x2E;
		case VK_OEM_4: return 0x2F;
		case VK_OEM_6: return 0x30;
		case VK_OEM_5: return 0x31;
		case VK_OEM_1: return 0x33;
		case VK_OEM_7: return 0x34;
		case VK_OEM_3: return 0x35;
		case VK_OEM_COMMA: return 0x36;
		case VK_OEM_PERIOD: return 0x37;
		case VK_OEM_2: return 0x38;
		case VK_CAPITAL: return 0x39;
		case VK_SNAPSHOT: return 0x46;
		case VK_SCROLL: return 0x47;
		case VK_PAUSE: return 0x48;
		case VK_INSERT: return 0x49;
		case VK_HOME: return 0x4A;
		case VK_PRIOR: return 0x4B;
		case VK_DELETE: return 0x4C;
		case VK_END: return 0x4D;
		case VK_NEXT: return 0x4E;
		case VK_RIGHT: return 0x4F;
		case VK_LEFT: return 0x50;
		case VK_DOWN: return 0x51;
		case VK_UP: return 0x52;
		case VK_NUMLOCK: return 0x53;
		case VK_DIVIDE: return 0x54;
		case VK_MULTIPLY: return 0x55;
		case VK_SUBTRACT: return 0x56;
		case VK_ADD: return 0x57;
		case VK_NUMPAD0: return 0x62;
		case VK_DECIMAL: return 0x63;
		case VK_OEM_102: return 0x64;
		case VK_APPS: return 0x65;
		// Modifiers (usages 0xE0-0xE7 are turned into modifier bits)
		case VK_LCONTROL: case VK_CONTROL: return 0xE0;
		case VK_LSHIFT: case VK_SHIFT: return 0xE1;
		case VK_LMENU: case VK_MENU: return 0xE2;
		case VK_LWIN: return 0xE3;
		case VK_RCONTROL: return 0xE4;
		case VK_RSHIFT: return 0xE5;
		case VK_RMENU: return 0xE6;
		case VK_RWIN: return 0xE7;
		}
		return 0;
	}

	// Ask the helper for the devices over its control pipe, then open their shared memory.
	void initWorker()
	{
		for (int attempt = 0; attempt < 120 && enabled && !stopping; ++attempt)
		{
			HANDLE pipe = CreateFileW(L"\\\\.\\pipe\\JSM_HID_Control", GENERIC_READ | GENERIC_WRITE, 0, nullptr,
			  OPEN_EXISTING, 0, nullptr);
			if (pipe == INVALID_HANDLE_VALUE)
			{
				Sleep(500); // helper not up yet
				continue;
			}
			char request = 'D';
			DWORD n = 0;
			int32_t reply[3] = {};
			bool got = WriteFile(pipe, &request, 1, &n, nullptr) && n == 1 &&
			  ReadFile(pipe, reply, sizeof(reply), &n, nullptr) && n == sizeof(reply);
			CloseHandle(pipe);
			if (!got)
			{
				Sleep(500);
				continue;
			}
			if (reply[0] != 0)
			{
				std::cout << "JsmHidHelper could not create the virtual devices. Using SendInput.\n";
				showPopup(L"JsmHidHelper could not create the virtual keyboard and mouse. JoyShockMapper is using normal SendInput instead.");
				return;
			}
			if (!mouseDev.open(reply[1]) || !kbdDev.open(reply[2]))
			{
				const DWORD openError = GetLastError();
				std::cout << "Could not open the virtual devices (error " << openError << "). Using SendInput.\n";
				showPopup(L"JoyShockMapper could not open the virtual keyboard and mouse (error " + std::to_wstring(openError) +
				  L"). It is using normal SendInput instead.");
				mouseDev.close();
				kbdDev.close();
				return;
			}
			mouseButtons = 0;
			kbdMods = 0;
			kbdKeys.clear();
			ready = true;
			std::cout << "Virtual keyboard and mouse are ready.\n";
			return;
		}
		if (enabled && !stopping)
		{
			std::cout << "Could not reach JsmHidHelper. Using SendInput.\n";
			showPopup(L"JoyShockMapper could not reach JsmHidHelper after 60 seconds (was the administrator prompt answered?). It is using normal SendInput instead.");
		}
	}

	// Release everything that is held, stop writing, close the shared memory.
	void shutdownDevices()
	{
		if (ready)
		{
			{
				std::lock_guard<std::mutex> g(stateLock);
				mouseButtons = 0;
				kbdMods = 0;
				kbdKeys.clear();
				pushMouse(0, 0, 0, 0, true);
				pushKeyboard();
			}
			// give the last release reports a moment to go out
			for (int i = 0; i < 50; ++i)
			{
				{
					std::lock_guard<std::mutex> a(mouseDev.lock);
					std::lock_guard<std::mutex> b(kbdDev.lock);
					mouseDev.pump();
					kbdDev.pump();
					if (mouseDev.queue.empty() && kbdDev.queue.empty()) break;
				}
				Sleep(2);
			}
		}
		ready = false;
		stopping = true;
		kickWriter();
		if (writerThread.joinable()) writerThread.join();
		std::lock_guard<std::mutex> a(mouseDev.lock);
		std::lock_guard<std::mutex> b(kbdDev.lock);
		mouseDev.close();
		kbdDev.close();
	}

	void setEnabled(bool on)
	{
		if (on == enabled) return;
		if (on)
		{
			enabled = true;
			stopping = false;
			if (!wakeEvent) wakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
			writerThread = std::thread(writerLoop);
			if (initThread.joinable()) initThread.join();
			initThread = std::thread(initWorker);
		}
		else
		{
			enabled = false;
			stopping = true;
			if (initThread.joinable())
			{
				// The init thread may be waiting for the helper to answer: cancel that wait so we never hang.
				CancelSynchronousIo((HANDLE)initThread.native_handle());
				initThread.join();
			}
			shutdownDevices();
		}
	}
}

// ---- hooks used by InputHelpers.cpp ----

bool VirtualHidActive()
{
	return enabled && ready;
}

bool VirtualHidMouse(uint16_t code, bool pressed)
{
	if (!VirtualHidActive()) return false;
	switch (code)
	{
	case VK_LBUTTON: mouseButton(0, pressed); return true;
	case VK_RBUTTON: mouseButton(1, pressed); return true;
	case VK_MBUTTON: mouseButton(2, pressed); return true;
	case VK_XBUTTON1: mouseButton(3, pressed); return true;
	case VK_XBUTTON2: mouseButton(4, pressed); return true;
	case V_WHEEL_UP: if (pressed) mouseWheel(1); return true;    // the wheel has no release event
	case V_WHEEL_DOWN: if (pressed) mouseWheel(-1); return true;
	}
	return false;
}

bool VirtualHidKey(uint16_t vk, bool pressed)
{
	if (!VirtualHidActive()) return false;
	uint8_t usage = vkToHid(vk);
	if (usage == 0) return false; // no HID equivalent: let SendInput handle it
	keyboardKey(usage, pressed);
	return true;
}

bool VirtualHidMove(int dx, int dy)
{
	if (!VirtualHidActive()) return false;
	if (dx != 0 || dy != 0) mouseMove(dx, dy);
	return true;
}

// ---- starting and stopping the helper from JSM ----

static bool hidHelperStartedByJsm = false;

static bool hidHelperIsRunning()
{
	// The helper holds a named mutex. If it was started elevated, a normal process may get "access denied"
	// when opening it, which still proves it exists.
	HANDLE h = OpenMutexW(SYNCHRONIZE, FALSE, L"Global\\JsmHidHelper");
	if (h)
	{
		CloseHandle(h);
		return true;
	}
	return GetLastError() == ERROR_ACCESS_DENIED;
}

// Starts JsmHidHelper.exe from JSM's own folder, asking for administrator rights (the UAC prompt).
static HidHelperStart launchHelperElevated()
{
	wchar_t exePath[MAX_PATH] = {};
	GetModuleFileNameW(nullptr, exePath, MAX_PATH);
	std::filesystem::path dir = std::filesystem::path(exePath).parent_path();
	std::filesystem::path helper = dir / L"JsmHidHelper.exe";
	if (!std::filesystem::exists(helper))
	{
		showPopup(L"JsmHidHelper.exe was not found, so JoyShockMapper is using normal SendInput.\n\nIt must be in the same folder as JoyShockMapper.exe:\n" +
		  dir.wstring() + L"\n\n(Copy it there again if you unzipped a new JoyShockMapper build.)");
		return HidHelperStart::NotFound;
	}

	SHELLEXECUTEINFOW sei{};
	sei.cbSize = sizeof(sei);
	sei.fMask = SEE_MASK_NOCLOSEPROCESS;
	sei.lpVerb = L"runas";
	sei.lpFile = helper.c_str();
	sei.lpDirectory = dir.c_str();
	sei.nShow = SW_SHOWNORMAL;
	if (!ShellExecuteExW(&sei))
	{
		showPopup(L"JsmHidHelper could not be started (the administrator prompt was declined or failed), so JoyShockMapper is using normal SendInput.");
		return HidHelperStart::Failed;
	}
	if (sei.hProcess)
		CloseHandle(sei.hProcess);
	hidHelperStartedByJsm = true;
	return HidHelperStart::Started;
}

// If the user made a scheduled task named JsmHidHelper (see the helper's README), run it: no UAC prompt.
static bool runHelperScheduledTask()
{
	wchar_t cmd[] = L"schtasks.exe /run /tn JsmHidHelper";
	STARTUPINFOW si{};
	si.cb = sizeof(si);
	PROCESS_INFORMATION pi{};
	if (!CreateProcessW(nullptr, cmd, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
		return false;
	DWORD code = 1;
	if (WaitForSingleObject(pi.hProcess, 5000) == WAIT_OBJECT_0)
		GetExitCodeProcess(pi.hProcess, &code);
	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);
	return code == 0;
}

HidHelperStart StartHidHelper()
{
	if (hidHelperIsRunning())
	{
		setEnabled(true);
		return HidHelperStart::AlreadyRunning;
	}

	if (runHelperScheduledTask())
	{
		hidHelperStartedByJsm = true;
		setEnabled(true);
		// A task that no longer works (for example it points at a file that was moved) still reports success. If the
		// helper has not appeared after ten seconds, fall back to starting it with the normal administrator prompt.
		std::thread([]()
		  {
			  for (int i = 0; i < 20 && enabled && !hidHelperIsRunning(); ++i)
				  Sleep(500);
			  if (enabled && !hidHelperIsRunning())
				  launchHelperElevated();
		  })
		  .detach();
		return HidHelperStart::Started;
	}

	HidHelperStart result = launchHelperElevated();
	if (result == HidHelperStart::Started)
		setEnabled(true);
	return result;
}

void StopHidHelper()
{
	setEnabled(false); // releases anything held and closes the shared memory first
	if (!hidHelperStartedByJsm)
		return;
	hidHelperStartedByJsm = false;

	// Ask the helper to close. It may still be installing its driver, so give its control pipe a few seconds.
	for (int i = 0; i < 30; ++i)
	{
		HANDLE pipe = CreateFileW(L"\\\\.\\pipe\\JSM_HID_Control", GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
		if (pipe != INVALID_HANDLE_VALUE)
		{
			char quit = 'Q';
			DWORD n = 0;
			WriteFile(pipe, &quit, 1, &n, nullptr);
			CloseHandle(pipe);
			return;
		}
		Sleep(100);
	}
}
#endif
