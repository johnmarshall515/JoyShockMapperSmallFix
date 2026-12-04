JsmHidHelper
============
Gives JoyShockMapper real (virtual) keyboard and mouse devices via HIDMaestro. It runs hidden in the background:
no window and no tray icon.

1. Get HIDMaestro.Core.dll and put it in the "lib" folder here.
   (HIDMaestro's GitHub Releases page, or the copy that ships with PadForge in Resources\HIDMaestro.)
2. Build:  dotnet publish -c Release      (needs the .NET 10 SDK)
   or run the "Build JsmHidHelper" workflow in GitHub Actions.
3. Put JsmHidHelper.exe in the same folder as JoyShockMapper.exe and add this line to OnStartup.txt:
     HID_HELPER = ON
   JSM then starts the helper when it starts and closes it when JSM closes (only if JSM started it; a helper
   you started yourself is left running). HID_HELPER = OFF closes it right away.
   The first run installs HIDMaestro's driver and a locally trusted certificate.

To close a helper that JSM did not start, run:   JsmHidHelper.exe --quit
(it asks for administrator rights like the helper itself, then asks the running helper to close).

No administrator (UAC) prompt each time
---------------------------------------
Create a scheduled task once, in an administrator command prompt (adjust the path). JSM runs this task
automatically if it exists, and the task never starts on its own:
  schtasks /create /tn "JsmHidHelper" /tr "\"C:\path\to\JsmHidHelper.exe\"" /sc once /st 00:00 /rl highest

Direct mode (lowest CPU)
------------------------
By default JSM sends every mouse move and key press to this helper, which passes it to the virtual devices.
Direct mode skips the helper for that: JSM writes the reports into the virtual devices itself, so the helper sits
idle. Add this line to OnStartup.txt (after HID_HELPER = ON):
  HID_DIRECT = ON
JSM's console prints "HID_DIRECT: ready" when it is working. If anything fails it prints why and keeps using the
normal path, so input never stops. HID_DIRECT = OFF returns to the normal path immediately.
In direct mode the helper creates two extra, plain virtual devices ("JSM Virtual Mouse" and "JSM Virtual
Keyboard") the first time JSM asks, and loosens the permissions on their shared memory so JSM can use it without
administrator rights.

Memory
------
The helper asks Windows to move its idle memory out of RAM at startup, after JSM disconnects, and whenever no
input has arrived for a minute. The memory is paged back in on demand.

Uninstall HIDMaestro completely with HIDMaestroUninstall.exe (in HIDMaestro's release ZIP).
