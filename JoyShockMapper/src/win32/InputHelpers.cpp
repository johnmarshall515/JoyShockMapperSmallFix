#include "InputHelpers.h"
#include <thread>
#include <mutex>
#include <filesystem>
#include <shellapi.h>
#include <cstdint>

#include <unordered_map>
#include <deque>
#include <vector>
#include <atomic>
#include <algorithm>
#include <iostream>

// ---------------------------------------------------------------------------------------------
// Optional virtual HID helper (JsmHidHelper.exe, built on HIDMaestro).
// When the helper is running, mouse movement, mouse buttons, wheel and keyboard keys are sent to it over a
// named pipe so Windows sees them as coming from a real keyboard and mouse. If the helper is not running, or a
// key has no HID equivalent, everything falls back to SendInput exactly as before.
// ---------------------------------------------------------------------------------------------

// Defined further down: is JsmHidHelper running?
static bool hidHelperIsRunning();

// Direct-mode routing (defined further down)
namespace HidDirect
{
	static bool active();
	static void move(int dx, int dy);
	static void button(int index, bool down);
	static void wheel(int detents);
	static void key(uint8_t usage, bool down);
}

namespace HidHelper
{
#pragma pack(push, 1)
	struct Msg
	{
		uint8_t type;
		uint8_t pad[3];
		int32_t a;
		int32_t b;
	};
#pragma pack(pop)

	enum : uint8_t
	{
		MSG_MOVE = 1,   // a = dx, b = dy
		MSG_BUTTON = 2, // a = button index (0 left, 1 right, 2 middle, 3 back, 4 forward), b = 1 down / 0 up
		MSG_WHEEL = 3,  // a = detents, positive is up
		MSG_KEY = 4,    // a = HID keyboard usage, b = 1 down / 0 up
		MSG_QUIT = 6,   // ask the helper to close
	};

	static std::mutex lock;
	static HANDLE pipe = INVALID_HANDLE_VALUE;
	static ULONGLONG nextTry = 0;

	// Caller holds the lock
	static bool ensureLocked()
	{
		if (pipe != INVALID_HANDLE_VALUE)
			return true;
		ULONGLONG now = GetTickCount64();
		if (now < nextTry)
			return false;
		nextTry = now + 1000; // don't hammer CreateFile when the helper isn't running
		pipe = CreateFileW(L"\\\\.\\pipe\\JSM_HID_Input", GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
		return pipe != INVALID_HANDLE_VALUE;
	}

	static bool connected()
	{
		std::lock_guard<std::mutex> guard(lock);
		return ensureLocked();
	}

	static bool send(uint8_t type, int32_t a, int32_t b, bool forceConnect = false)
	{
		std::lock_guard<std::mutex> guard(lock);
		if (forceConnect)
			nextTry = 0;
		if (!ensureLocked())
			return false;
		Msg m{};
		m.type = type;
		m.a = a;
		m.b = b;
		DWORD written = 0;
		if (!WriteFile(pipe, &m, sizeof(m), &written, nullptr) || written != sizeof(m))
		{
			CloseHandle(pipe);
			pipe = INVALID_HANDLE_VALUE;
			return false;
		}
		return true;
	}

	// Drop the connection (used after asking the helper to quit)
	static void disconnect()
	{
		std::lock_guard<std::mutex> guard(lock);
		if (pipe != INVALID_HANDLE_VALUE)
		{
			CloseHandle(pipe);
			pipe = INVALID_HANDLE_VALUE;
		}
		nextTry = GetTickCount64() + 5000;
	}

	// Windows virtual-key code -> HID keyboard usage (Keyboard/Keypad page). 0 means "no mapping".
	static uint8_t vkToHid(uint16_t vk)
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
		// Modifiers (the helper turns usages 0xE0-0xE7 into modifier bits)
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

	// Returns true if the helper handled the mouse button / wheel event.
	static bool mouse(uint16_t code, bool pressed)
	{
		if (HidDirect::active())
		{
			switch (code)
			{
			case VK_LBUTTON: HidDirect::button(0, pressed); return true;
			case VK_RBUTTON: HidDirect::button(1, pressed); return true;
			case VK_MBUTTON: HidDirect::button(2, pressed); return true;
			case VK_XBUTTON1: HidDirect::button(3, pressed); return true;
			case VK_XBUTTON2: HidDirect::button(4, pressed); return true;
			case V_WHEEL_UP: if (pressed) HidDirect::wheel(1); return true;
			case V_WHEEL_DOWN: if (pressed) HidDirect::wheel(-1); return true;
			}
			return false;
		}
		if (!connected())
			return false;
		switch (code)
		{
		case VK_LBUTTON: return send(MSG_BUTTON, 0, pressed);
		case VK_RBUTTON: return send(MSG_BUTTON, 1, pressed);
		case VK_MBUTTON: return send(MSG_BUTTON, 2, pressed);
		case VK_XBUTTON1: return send(MSG_BUTTON, 3, pressed);
		case VK_XBUTTON2: return send(MSG_BUTTON, 4, pressed);
		case V_WHEEL_UP: return pressed ? send(MSG_WHEEL, 1, 0) : true;   // wheel has no release event
		case V_WHEEL_DOWN: return pressed ? send(MSG_WHEEL, -1, 0) : true;
		}
		return false;
	}
}


// ---------------------------------------------------------------------------------------------
// Direct mode (HID_DIRECT = ON). JSM writes its own mouse and keyboard reports straight into HIDMaestro's shared
// memory, with no helper process in the path. JsmHidHelper only creates the two virtual devices and loosens the
// permissions on their shared memory (see its DirectDevices.cs); JSM asks for them over \\.\pipe\JSM_HID_Control.
//
// The shared-memory layout and the writing rules follow HIDMaestro's SharedMemoryIO.cs, through the FlexInput
// project's port of it (MIT license). A device's input section is a single slot holding only the LATEST report,
// so a second report written before the driver has read the first one would overwrite it and lose that movement
// or key press. To prevent that, a report is only written once the driver has acknowledged the previous one;
// anything that arrives sooner waits in a small queue (movement is merged) and goes out as soon as it can.
// ---------------------------------------------------------------------------------------------
namespace HidDirect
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

	static Device mouseDev, kbdDev;
	static std::atomic<bool> enabled{ false }; // HID_DIRECT setting
	static std::atomic<bool> ready{ false };   // devices opened, reports can be written
	static std::atomic<bool> stopping{ false };
	static std::thread initThread, writerThread;
	static HANDLE wakeEvent = nullptr;
	static uint8_t mouseButtons = 0;
	static uint8_t kbdMods = 0;
	static std::vector<uint8_t> kbdKeys;

	static void kickWriter()
	{
		if (wakeEvent) SetEvent(wakeEvent);
	}

	// Retries the queued reports of a device that was still waiting for the driver.
	static void writerLoop()
	{
		int idleTicks = 0;
		while (!stopping)
		{
			WaitForSingleObject(wakeEvent, 100);
			// If the helper was closed, its devices are gone and reports would go nowhere: go back to the normal path.
			if (ready && ++idleTicks >= 10)
			{
				idleTicks = 0;
				if (!hidHelperIsRunning())
				{
					ready = false;
					std::cout << "HID_DIRECT: JsmHidHelper was closed. Using the normal path. "
					             "Set HID_DIRECT = OFF then ON after starting the helper again.\n";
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

	static bool active() { return enabled && ready; }

	static void pushMouse(uint8_t buttons, int dx, int dy, int wheel, bool buttonChange)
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

	static void pushKeyboard()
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

	static std::mutex stateLock;

	static void move(int dx, int dy)
	{
		std::lock_guard<std::mutex> g(stateLock);
		pushMouse(mouseButtons, dx, dy, 0, false);
	}

	static void button(int index, bool down)
	{
		std::lock_guard<std::mutex> g(stateLock);
		uint8_t bit = uint8_t(1u << index);
		mouseButtons = down ? (mouseButtons | bit) : (mouseButtons & ~bit);
		pushMouse(mouseButtons, 0, 0, 0, true);
	}

	static void wheel(int detents)
	{
		std::lock_guard<std::mutex> g(stateLock);
		pushMouse(mouseButtons, 0, 0, detents, false);
	}

	static void key(uint8_t usage, bool down)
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

	// Ask the helper for the devices (it creates them on first request), then open their shared memory.
	static void initWorker()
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
				std::cout << "HID_DIRECT: the helper could not create the direct devices. Using the normal path.\n";
				return;
			}
			bool ok = mouseDev.open(reply[1]) && kbdDev.open(reply[2]);
			if (!ok)
			{
				std::cout << "HID_DIRECT: could not open the devices' shared memory (error " << GetLastError()
				          << "). Using the normal path.\n";
				mouseDev.close();
				kbdDev.close();
				return;
			}
			mouseButtons = 0;
			kbdMods = 0;
			kbdKeys.clear();
			ready = true;
			std::cout << "HID_DIRECT: ready. JSM now writes mouse and keyboard input directly.\n";
			return;
		}
		if (enabled && !stopping)
			std::cout << "HID_DIRECT: could not reach JsmHidHelper. Using the normal path.\n";
	}

	// Release everything that is held, stop writing, close the shared memory.
	static void shutdownDevices()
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

	static void setEnabled(bool on)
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

void HidDirectEnable(bool on)
{
	HidDirect::setEnabled(on);
}

void HidDirectShutdown()
{
	HidDirect::setEnabled(false);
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

HidHelperStart StartHidHelper()
{
	if (hidHelperIsRunning())
		return HidHelperStart::AlreadyRunning;

	// 1. If the user made a scheduled task named JsmHidHelper (see the helper's README), run it: no UAC prompt.
	{
		wchar_t cmd[] = L"schtasks.exe /run /tn JsmHidHelper";
		STARTUPINFOW si{};
		si.cb = sizeof(si);
		PROCESS_INFORMATION pi{};
		if (CreateProcessW(nullptr, cmd, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
		{
			DWORD code = 1;
			if (WaitForSingleObject(pi.hProcess, 5000) == WAIT_OBJECT_0)
				GetExitCodeProcess(pi.hProcess, &code);
			CloseHandle(pi.hThread);
			CloseHandle(pi.hProcess);
			if (code == 0)
			{
				hidHelperStartedByJsm = true;
				return HidHelperStart::Started;
			}
		}
	}

	// 2. Otherwise start JsmHidHelper.exe from JSM's own folder, asking for administrator rights.
	wchar_t exePath[MAX_PATH] = {};
	GetModuleFileNameW(nullptr, exePath, MAX_PATH);
	std::filesystem::path dir = std::filesystem::path(exePath).parent_path();
	std::filesystem::path helper = dir / L"JsmHidHelper.exe";
	if (!std::filesystem::exists(helper))
		return HidHelperStart::NotFound;

	SHELLEXECUTEINFOW sei{};
	sei.cbSize = sizeof(sei);
	sei.fMask = SEE_MASK_NOCLOSEPROCESS;
	sei.lpVerb = L"runas";
	sei.lpFile = helper.c_str();
	sei.lpDirectory = dir.c_str();
	sei.nShow = SW_SHOWNORMAL;
	if (!ShellExecuteExW(&sei))
		return HidHelperStart::Failed;
	if (sei.hProcess)
		CloseHandle(sei.hProcess);
	hidHelperStartedByJsm = true;
	return HidHelperStart::Started;
}

void StopHidHelper()
{
	HidDirectShutdown();
	if (!hidHelperStartedByJsm)
		return;
	hidHelperStartedByJsm = false;
	// The helper may still be installing its driver, so give its pipe a few seconds to appear.
	for (int i = 0; i < 30; ++i)
	{
		if (HidHelper::send(HidHelper::MSG_QUIT, 0, 0, true))
		{
			HidHelper::disconnect();
			return;
		}
		Sleep(100);
	}
}

static float accumulatedX = 0;
static float accumulatedY = 0;

// Windows' mouse speed settings translate non-linearly to speed.
// Thankfully, the mappings are available here: https://liquipedia.net/counterstrike/Mouse_settings#Windows_Sensitivity
static float windowsSensitivityMappings[] = {
	0.0, // mouse sensitivity range is 1-20, so just put nothing in the 0th element
	1.0 / 32.0,
	1.0 / 16.0,
	1.0 / 8.0,
	2.0 / 8.0,
	3.0 / 8.0,
	4.0 / 8.0,
	5.0 / 8.0,
	6.0 / 8.0,
	7.0 / 8.0,
	1.0,
	1.25,
	1.5,
	1.75,
	2.0,
	2.25,
	2.5,
	2.75,
	3.0,
	3.25,
	3.5
};

// get the user's mouse sensitivity multiplier from the user. In Windows it's an int, but who cares? it's well within range for float to represent it exactly
// also, if this is ported to other platforms, we might want non-integer sensitivities
float getMouseSpeed()
{
	int result;
	if (SystemParametersInfo(SPI_GETMOUSESPEED, 0, &result, 0) && result >= 1 && result <= 20)
	{
		return windowsSensitivityMappings[result];
	}
	return 1.0;
}

// Map a VK id to mouse event id press (0) or release (1) and mouseData (2) complementary info
unordered_map<WORD, tuple<DWORD, DWORD, DWORD>> mouseMaps = {
	{ VK_LBUTTON, { MOUSEEVENTF_LEFTDOWN, MOUSEEVENTF_LEFTUP, 0 } },
	{ VK_RBUTTON, { MOUSEEVENTF_RIGHTDOWN, MOUSEEVENTF_RIGHTUP, 0 } },
	{ VK_MBUTTON, { MOUSEEVENTF_MIDDLEDOWN, MOUSEEVENTF_MIDDLEUP, 0 } },
	{ VK_XBUTTON1, { MOUSEEVENTF_XDOWN, MOUSEEVENTF_XUP, XBUTTON1 } },
	{ VK_XBUTTON2, { MOUSEEVENTF_XDOWN, MOUSEEVENTF_XUP, XBUTTON2 } },
	{ V_WHEEL_UP, { MOUSEEVENTF_WHEEL, 0, WHEEL_DELTA } },
	{ V_WHEEL_DOWN, { MOUSEEVENTF_WHEEL, 0, -WHEEL_DELTA } },
};

// send mouse button
int pressMouse(KeyCode vkKey, bool isPressed)
{
	if (HidHelper::mouse(vkKey.code, isPressed))
		return 1;

	// https://docs.microsoft.com/en-us/windows/win32/api/winuser/ns-winuser-mouseinput
	auto val = mouseMaps[vkKey.code];

	INPUT input;
	input.type = INPUT_MOUSE;
	input.mi.time = 0;
	input.mi.dx = 0;
	input.mi.dy = 0;
	input.mi.dwFlags = isPressed ? get<0>(val) : get<1>(val);
	input.mi.mouseData = get<2>(val);
	if (input.mi.dwFlags)
	{ // Ignore if there's no event ID (ex: "wheel release")
		auto result = SendInput(1, &input, sizeof(input));
		//COUT << key.name << '\n';
		//COUT << key.key << '\n';
		return result;
	}
	return 0;
}

//// send mouse button
//int pressMouse(KeyCode key, bool isPressed)
//{
//	INPUT input;
//	input.type = INPUT_MOUSE;
//	if (key == VK_LBUTTON)
//	{
//		input.mi.dwFlags = isPressed ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP;
//	}
//	else {
//		input.mi.dwFlags = isPressed ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP;
//	}
//	input.mi.mouseData = 0;
//	input.mi.time = 0;
//	input.mi.dx = 0;
//	input.mi.dy = 0;
//	return SendInput(1, &input, sizeof(input));
//}

bool isNumLockKey(KeyCode key)
{
	static array<uint8_t, 7> keys { VK_DECIMAL, VK_HOME, VK_END, VK_INSERT, VK_DELETE, VK_PRIOR, VK_NEXT};
	return (key.code >= VK_NUMPAD0 && key.code <= VK_NUMPAD9) || find(keys.begin(), keys.end(), key.code) != keys.end();
}

bool isExtendedKey(KeyCode key)
{
	return ((key.code >= VK_PRIOR && key.code <= VK_HELP) && key.code != VK_SNAPSHOT) ||
		(key.code >= VK_LWIN && key.code <= VK_DIVIDE) ||
		(key.code >= VK_BROWSER_BACK && key.code <= VK_LAUNCH_APP2);
}

// send key press
int pressKey(KeyCode vkKey, bool pressed)
{
	if (vkKey.code == 0)
		return 0;
	if (vkKey.code <= V_WHEEL_DOWN) // Highest mouse ID
		return pressMouse(vkKey, pressed);

	if (uint8_t hid = HidHelper::vkToHid(vkKey.code))
	{
		if (HidDirect::active())
		{
			HidDirect::key(hid, pressed);
			return 1;
		}
		if (HidHelper::send(HidHelper::MSG_KEY, hid, pressed))
			return 1;
	}

	INPUT input;
	memset(&input, 0, sizeof(INPUT));
	input.type = INPUT_KEYBOARD;
	input.ki.time = 0;
	input.ki.dwFlags = pressed ? 0 : KEYEVENTF_KEYUP;
	if (isExtendedKey(vkKey))
	{
		input.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
	}

	if (isNumLockKey(vkKey))
	{
		input.ki.wVk = vkKey.code;
		input.ki.wScan = 0;
	}
	else
	{
		input.ki.wVk = 0;
		input.ki.wScan = MapVirtualKey(vkKey.code, MAPVK_VK_TO_VSC);
		input.ki.dwFlags |= KEYEVENTF_SCANCODE;
	}

	return SendInput(1, &input, sizeof(input));
}

void moveMouse(float x, float y)
{
	accumulatedX += x;
	accumulatedY += y;

	int applicableX = (int)accumulatedX;
	int applicableY = (int)accumulatedY;

	accumulatedX -= applicableX;
	accumulatedY -= applicableY;
	//COUT << setprecision(4) << accumulatedX << ' ' << accumulatedY << '\n';

	if (HidDirect::active())
	{
		if (applicableX != 0 || applicableY != 0)
			HidDirect::move(applicableX, applicableY);
		return;
	}
	if (applicableX == 0 && applicableY == 0 && HidHelper::connected())
		return;
	if (HidHelper::send(HidHelper::MSG_MOVE, applicableX, applicableY))
		return;

	INPUT input;
	input.type = INPUT_MOUSE;
	input.mi.mouseData = 0;
	input.mi.time = 0;
	input.mi.dx = applicableX;
	input.mi.dy = applicableY;
	input.mi.dwFlags = MOUSEEVENTF_MOVE;
	SendInput(1, &input, sizeof(input));
}

void setMouseNorm(float x, float y)
{
	INPUT input;
	input.type = INPUT_MOUSE;
	input.mi.mouseData = 0;
	input.mi.time = 0;
	input.mi.dx = LONG(roundf(65535.0f * x));
	input.mi.dy = LONG(roundf(65535.0f * y));
	input.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE;
	SendInput(1, &input, sizeof(input));
}

BOOL WriteToConsole(string_view command)
{
	static const INPUT_RECORD ESC_DOWN = { KEY_EVENT, { TRUE, 1, VK_ESCAPE, WORD(MapVirtualKey(VK_ESCAPE, MAPVK_VK_TO_VSC)), VK_ESCAPE, 0 } };
	static const INPUT_RECORD ESC_UP = { KEY_EVENT, { FALSE, 1, VK_ESCAPE, WORD(MapVirtualKey(VK_ESCAPE, MAPVK_VK_TO_VSC)), VK_ESCAPE, 0 } };
	static const INPUT_RECORD RET_DOWN = { KEY_EVENT, { TRUE, 1, VK_RETURN, WORD(MapVirtualKey(VK_RETURN, MAPVK_VK_TO_VSC)), VK_RETURN, 0 } };
	static const INPUT_RECORD RET_UP = { KEY_EVENT, { FALSE, 1, VK_RETURN, WORD(MapVirtualKey(VK_RETURN, MAPVK_VK_TO_VSC)), VK_RETURN, 0 } };

	vector<INPUT_RECORD> inputs(0);
	inputs.reserve(command.size() + 4);
	inputs.push_back(ESC_DOWN);
	inputs.push_back(ESC_UP);

	for (auto c : command)
	{
		INPUT_RECORD ir;
		ir.EventType = KEY_EVENT;
		ir.Event.KeyEvent.bKeyDown = TRUE;
		ir.Event.KeyEvent.wRepeatCount = 1;
		string name(1, toupper(c));
		auto vkc = nameToKey(name);
		ir.Event.KeyEvent.wVirtualKeyCode = vkc;
		ir.Event.KeyEvent.wVirtualScanCode = MapVirtualKey(vkc, MAPVK_VK_TO_VSC);
		ir.Event.KeyEvent.uChar.UnicodeChar = c;
		ir.Event.KeyEvent.dwControlKeyState = 0;

		inputs.push_back(ir);
	}
	inputs.push_back(RET_DOWN);
	inputs.push_back(RET_UP);

	// Open the console input buffer directly so this works even when stdin has been
	// redirected to a pipe (e.g. when launched as a child process by the GUI).
	HANDLE hConIn = CreateFileA("CONIN$", GENERIC_READ | GENERIC_WRITE,
	    FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
	if (hConIn == INVALID_HANDLE_VALUE)
	{
		hConIn = GetStdHandle(STD_INPUT_HANDLE); // fallback for consoleless environments
	}

	DWORD written = 0;
	if (WriteConsoleInput(hConIn, inputs.data(), inputs.size(), &written) == FALSE)
	{
		auto err = GetLastError();
		CERR << "Error writing to console input: " << err << '\n';
	}
	FlushConsoleInputBuffer(hConIn);
	if (hConIn != GetStdHandle(STD_INPUT_HANDLE))
	{
		CloseHandle(hConIn);
	}
	return written == inputs.size();
}

BOOL WINAPI ConsoleCtrlHandler(DWORD dwCtrlType)
{
	// https://docs.microsoft.com/en-us/windows/console/handlerroutine
	switch (dwCtrlType)
	{
	case CTRL_C_EVENT:
	case CTRL_BREAK_EVENT:
	case CTRL_CLOSE_EVENT:
		WriteToConsole("QUIT");
		return TRUE;
	}
	return FALSE;
};

// just setting up the console with standard stuff
void initConsole()
{
	AllocConsole();
	SetConsoleTitle(L"JoyShockMapper");
	// https://stackoverflow.com/a/15547699/1130520
	freopen_s((FILE **)stdin, "conin$", "r", stdin);
	freopen_s((FILE **)stdout, "conout$", "w", stdout);
	freopen_s((FILE **)stderr, "conout$", "w", stderr);
	SetConsoleCtrlHandler(&ConsoleCtrlHandler, TRUE);
}

tuple<string, string> GetActiveWindowName()
{
	HWND activeWindow = GetForegroundWindow();
	if (activeWindow)
	{
		string module(256, '\0');
		string title(256, '\0');
		GetWindowTextA(activeWindow, &title[0], title.size()); //note: C++11 only
		title.resize(strlen(title.c_str()));
		DWORD pid;
		// https://stackoverflow.com/questions/14745320/get-active-processname-in-vc
		if (GetWindowThreadProcessId(activeWindow, &pid))
		{
			HANDLE hProcess = OpenProcess(PROCESS_QUERY_INFORMATION, FALSE, pid);
			if (hProcess)
			{
				DWORD len = DWORD(module.size());
				if (QueryFullProcessImageNameA(hProcess, 0, &module[0], &len))
				{
					auto pos = module.find_last_of("\\");
					module = module.substr(pos + 1, module.size() - pos);
					module.resize(strlen(module.c_str()));
					if (title.empty())
					{
						title = module;
					}
				}
				CloseHandle(hProcess);
				return { module, title };
			}
		}
	}
	return { "", "" };
}

vector<string> ListDirectory(string directory)
{
	vector<string> fileListing;

	// Prepare string for use with FindFile functions.  First, copy the
	// string to a buffer, then append '\*' to the directory name.

	if (directory[directory.size() - 1] != '\\')
		directory.append("\\");
	directory.append("*");

	// Find the first file in the directory.

	WIN32_FIND_DATAA ffd;
	auto hFind = FindFirstFileA(directory.c_str(), &ffd);

	if (hFind == INVALID_HANDLE_VALUE)
	{
		return {};
	}

	// List all the files in the directory with some info about them.

	do
	{
		// Ignore directories
		if ((ffd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0)

		{
			fileListing.push_back(ffd.cFileName);
			//COUT << "File: " << ffd.cFileName << '\n';
		}
	} while (FindNextFileA(hFind, &ffd) != 0);

	auto dwError = GetLastError();
	if (dwError != ERROR_NO_MORE_FILES)
	{
		CERR << "Error code " << dwError << " raised with FindNextFile()\n";
	}

	FindClose(hFind);
	return fileListing;
}

string GetCWD()
{
	string cwd(MAX_PATH, '\0');
	GetCurrentDirectoryA(cwd.size(), &cwd[0]);
	cwd.resize(strlen(cwd.c_str()));
	return cwd;
}

bool SetCWD(string_view newCWD)
{
	return SetCurrentDirectoryA(newCWD.data()) == TRUE;
}

DWORD ShowOnlineHelp()
{
	COUT << "See the latest user manual at the web page below:\n" \
	     "https://github.com/Electronicks/JoyShockMapper/blob/master/README.md\n";
	return 0;
	// SECURE CODING! https://www.oreilly.com/library/view/secure-programming-cookbook/0596003943/ch01s08.html
	//STARTUPINFOA startupInfo;
	//PROCESS_INFORMATION procInfo;
	//memset(&startupInfo, 0, sizeof(STARTUPINFOA));
	//memset(&procInfo, 0, sizeof(PROCESS_INFORMATION));
	//auto success = CreateProcessA(NULL, R"(cmd /C "start https://github.com/JibbSmart/JoyShockMapper/blob/master/README.md")", NULL, NULL, FALSE, NORMAL_PRIORITY_CLASS, NULL, NULL, &startupInfo, &procInfo);
	//if (success == TRUE)
	//{
	//	CloseHandle(procInfo.hProcess);
	//	CloseHandle(procInfo.hThread);
	//	return 0;
	//}
	//return GetLastError();
}

void HideConsole()
{
	ShowWindow(GetConsoleWindow(), SW_HIDE);
}

void UnhideConsole()
{
	ShowWindow(GetConsoleWindow(), SW_SHOWMINIMIZED);
}

void ShowConsole()
{
	ShowWindow(GetConsoleWindow(), SW_SHOWDEFAULT);
	SetForegroundWindow(GetConsoleWindow());
}

void ReleaseConsole()
{
	::FreeConsole();
}

bool IsVisible()
{
	return IsWindowVisible(GetConsoleWindow());
}

bool isConsoleMinimized()
{
	return IsVisible() != FALSE && IsIconic(GetConsoleWindow()) != FALSE;
}

bool ClearConsole()
{
	HANDLE hStdout;

	hStdout = GetStdHandle(STD_OUTPUT_HANDLE);

	// Fetch existing console mode so we correctly add a flag and not turn off others
	DWORD mode = 0;
	if (!GetConsoleMode(hStdout, &mode))
	{
		return false;
	}

	// Hold original mode to restore on exit to be cooperative with other command-line apps.
	const DWORD originalMode = mode;
	mode |= ENABLE_VIRTUAL_TERMINAL_PROCESSING;

	// Try to set the mode.
	if (!SetConsoleMode(hStdout, mode))
	{
		return false;
	}

	// Write the sequence for clearing the display.
	DWORD written = 0;
	constexpr PCWSTR sequence = L"\x1b[2J\x1b[0;0H"; // Clear screen and move cursor to 0,0
	if (!WriteConsoleW(hStdout, sequence, lstrlen(sequence), &written, NULL))
	{
		// If we fail, try to restore the mode on the way out.
		SetConsoleMode(hStdout, originalMode);
		return false;
	}

	// To also clear the scroll back, emit L"\x1b[3J" as well.
	// 2J only clears the visible window and 3J only clears the scroll back.

	// Restore the mode on the way out to be nice to other command-line applications.
	SetConsoleMode(hStdout, originalMode);

	return true;
}
