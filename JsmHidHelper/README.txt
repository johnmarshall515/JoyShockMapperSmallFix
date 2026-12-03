JsmHidHelper
============
Gives JoyShockMapper a real (virtual) keyboard and mouse via HIDMaestro.

1. Get HIDMaestro.Core.dll and put it in the "lib" folder here.
   (HIDMaestro's GitHub Releases page, or the copy that ships with PadForge in Resources\HIDMaestro.)
2. Build:  dotnet publish -c Release      (needs the .NET 10 SDK)
   or run the "Build JsmHidHelper" workflow in GitHub Actions.
3. Run JsmHidHelper.exe as administrator BEFORE (or after) starting JoyShockMapper.
   The first run installs HIDMaestro's driver and a locally trusted certificate.
4. Close the helper to go back to normal SendInput. JSM falls back automatically.

Uninstall HIDMaestro completely with HIDMaestroUninstall.exe (in HIDMaestro's release ZIP).
