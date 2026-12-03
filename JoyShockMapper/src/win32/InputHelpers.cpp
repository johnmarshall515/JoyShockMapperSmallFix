#include "InputHelpers.h"
#include <thread>
#include <mutex>
#include <filesystem>
#include <shellapi.h>
#include <cstdint>

#include <unordered_map>

// ---------------------------------------------------------------------------------------------
// Optional virtual HID helper (JsmHidHelper.exe, built on HIDMaestro).
// When the helper is running, mouse movement, mouse buttons, wheel and keyboard keys are sent to it over a
// named pipe so Windows sees them as coming from a real keyboard and mouse. If the helper is not running, or a
// key has no HID equivalent, everything falls back to SendInput exactly as before.
// ---------------------------------------------------------------------------------------------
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
