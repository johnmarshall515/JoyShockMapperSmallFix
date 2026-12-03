JsmHidHelper
============
Gives JoyShockMapper a real (virtual) keyboard and mouse via HIDMaestro. Runs from the system tray.

1. Get HIDMaestro.Core.dll and put it in the "lib" folder here.
   (HIDMaestro's GitHub Releases page, or the copy that ships with PadForge in Resources\HIDMaestro.)
2. Build:  dotnet publish -c Release      (needs the .NET 10 SDK)
   or run the "Build JsmHidHelper" workflow in GitHub Actions.
3. Run JsmHidHelper.exe (it asks for administrator rights). Look for its icon in the system tray.
   Right-click the icon: the first line shows the status, "Exit" closes it.
   The first run installs HIDMaestro's driver and a locally trusted certificate.
4. Always close it with the tray "Exit" (not by killing it in Task Manager) so the virtual devices are removed cleanly.
   JSM falls back to normal SendInput automatically while the helper is closed.

Start it together with JoyShockMapper
-------------------------------------
Put JsmHidHelper.exe in the same folder as JoyShockMapper.exe, then add this line to OnStartup.txt:
  HID_HELPER = ON
JSM then starts the helper when it starts and closes it when JSM closes (only if JSM started it; a helper
you started yourself is left running). HID_HELPER = OFF closes it right away.

To avoid the administrator (UAC) prompt each time, create a scheduled task once, in an administrator command
prompt (adjust the path). JSM runs this task automatically if it exists, and the task never starts on its own:
  schtasks /create /tn "JsmHidHelper" /tr "\"C:\path\to\JsmHidHelper.exe\"" /sc once /st 00:00 /rl highest

Uninstall HIDMaestro completely with HIDMaestroUninstall.exe (in HIDMaestro's release ZIP).
