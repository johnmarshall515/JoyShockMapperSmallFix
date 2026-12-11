JsmHidHelper
============
Gives JoyShockMapper a virtual keyboard and mouse (through HIDMaestro) that games see as real hardware.
It runs hidden in the background: no window and no tray icon. HIDMaestro is built into JsmHidHelper.exe, so
there is nothing else to download or install.

Using it
--------
1. Put JsmHidHelper.exe in the same folder as JoyShockMapper.exe.
2. That's all. HID_HELPER is ON by default, so JSM starts the helper when it starts, connects to it, and closes it
   when JSM closes (only if JSM started it; a helper you started yourself is left running). To turn it off, add
   HID_HELPER = OFF to OnStartup.txt; setting it OFF while JSM is running disconnects and closes the helper right away.
   JSM keeps a connection to the helper open while it runs, and the helper closes itself when that connection ends, so
   it closes even if JSM crashes or is killed. A helper you started yourself is not tied to JSM and stays running.
3. The first run asks for administrator rights and installs HIDMaestro's driver and a locally trusted
   certificate. The console prints "Virtual keyboard and mouse are ready." when it is working.

Until the virtual devices are ready, and whenever the helper is closed, JSM simply uses normal SendInput, so
input never stops.

To close a helper that JSM did not start, run:   JsmHidHelper.exe --quit
(it asks for administrator rights like the helper itself, then asks the running helper to close).

No administrator (UAC) prompt each time
---------------------------------------
Create a scheduled task once, in an administrator command prompt (adjust the path). JSM runs this task
automatically if it exists, and the task never starts on its own:
  schtasks /create /tn "JsmHidHelper" /tr "\"C:\path\to\JsmHidHelper.exe\"" /sc once /st 00:00 /rl highest


Building it
-----------
Put HIDMaestro.Core.dll (from a HIDMaestro release) in the "lib" folder, then run
  dotnet publish -c Release           (needs the .NET 10 SDK)
or use the "Build JsmHidHelper" workflow in GitHub Actions. HIDMaestro is MIT licensed; keep its license
notice with any release.

Notes
-----
The helper creates two plain virtual devices, "JSM Virtual Mouse" and "JSM Virtual Keyboard", and loosens the
permissions on their shared memory so JSM can write to it without administrator rights.
Uninstall HIDMaestro completely with HIDMaestroUninstall.exe (in HIDMaestro's release ZIP).
