// JsmHidHelper: creates the virtual keyboard and mouse that JoyShockMapper types and moves with (HIDMaestro).
// It runs hidden, with no window and no tray icon. JSM starts it and closes it (HID_HELPER = ON in JSM's
// OnStartup.txt), or you can close it yourself by running  JsmHidHelper.exe --quit
//
// The helper is not in the input path. JSM asks it over the control pipe \\.\pipe\JSM_HID_Control for the two
// devices ('D'), then writes mouse and keyboard reports into their shared memory itself (see DirectDevices.cs).
// 'Q' on the same pipe closes the helper.

using System.Diagnostics;
using System.IO.Pipes;
using System.Runtime.InteropServices;
using System.Security.AccessControl;
using System.Security.Principal;
using HIDMaestro;

namespace JsmHidHelper;

static class Program
{
    static int Main(string[] args)
    {
        if (args.Contains("--quit"))
            return DirectControlServer.AskRunningHelperToQuit();

        using var singleInstance = new Mutex(true, @"Global\JsmHidHelper", out bool isFirst);
        if (!isFirst)
            return 1; // already running: exit quietly (JSM may try to start it again)

        if (!new WindowsPrincipal(WindowsIdentity.GetCurrent()).IsInRole(WindowsBuiltInRole.Administrator))
        {
            Fatal("JSM HID Helper must run as administrator.");
            return 1;
        }

        // A hidden background program can be treated as low-priority "efficiency mode" work by Windows, which
        // would delay the driver's handling of the devices. Opt out.
        DisablePowerThrottling();
        try { Process.GetCurrentProcess().PriorityClass = ProcessPriorityClass.High; } catch { }

        using var cts = new CancellationTokenSource();
        try
        {
            using var ctx = new HMContext();
            ctx.LoadDefaultProfiles();
            ctx.InstallDriver();

            using var devices = new DirectDevices(ctx);
            var (status, _, _) = devices.Ensure();
            if (status != 0)
                throw new InvalidOperationException("Could not create the virtual keyboard and mouse.");

            // Only the current user (and SYSTEM) may connect, never the network.
            var security = new PipeSecurity();
            security.AddAccessRule(new PipeAccessRule(new SecurityIdentifier(WellKnownSidType.NetworkSid, null),
                PipeAccessRights.FullControl, AccessControlType.Deny));
            // CreateNewInstance matters: the control pipe has several connections open at once (JSM's, and a
            // possible --quit), and Windows refuses to create a second instance unless the permissions allow it.
            security.AddAccessRule(new PipeAccessRule(WindowsIdentity.GetCurrent().User!,
                PipeAccessRights.ReadWrite | PipeAccessRights.CreateNewInstance, AccessControlType.Allow));
            security.AddAccessRule(new PipeAccessRule(new SecurityIdentifier(WellKnownSidType.LocalSystemSid, null),
                PipeAccessRights.FullControl, AccessControlType.Allow));

            TrimMemory(); // startup allocations are no longer needed
            DirectControlServer.Run(devices, security, cts.Token, () => cts.Cancel());
        }
        catch (Exception e)
        {
            Fatal("JSM HID Helper stopped:\n\n" + e.Message);
            return 1;
        }
        return 0;
    }

    [DllImport("user32.dll", CharSet = CharSet.Unicode)]
    private static extern int MessageBoxW(IntPtr window, string text, string caption, uint type);

    private static void Fatal(string message) => MessageBoxW(IntPtr.Zero, message, "JSM HID Helper", 0x10 /* error icon */);

    // ---- memory trimming ----
    [DllImport("kernel32.dll")]
    private static extern bool SetProcessWorkingSetSize(IntPtr process, IntPtr minimum, IntPtr maximum);

    // Ask Windows to move this process's idle pages out of RAM (they come back on demand). The helper does nothing
    // after JSM has opened its devices, so this is done once at startup and once after each request.
    internal static void TrimMemory()
    {
        try
        {
            SetProcessWorkingSetSize(Process.GetCurrentProcess().Handle, (IntPtr)(-1), (IntPtr)(-1));
        }
        catch { }
    }

    // ---- power throttling opt-out (EcoQoS) ----
    [StructLayout(LayoutKind.Sequential)]
    private struct ProcessPowerThrottlingState
    {
        public uint Version;
        public uint ControlMask;
        public uint StateMask;
    }

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool SetProcessInformation(IntPtr process, int informationClass,
        ref ProcessPowerThrottlingState info, uint size);

    private static void DisablePowerThrottling()
    {
        const int ProcessPowerThrottling = 4;
        const uint CurrentVersion = 1;
        const uint ExecutionSpeed = 0x1;
        const uint IgnoreTimerResolution = 0x4;
        var state = new ProcessPowerThrottlingState
        {
            Version = CurrentVersion,
            ControlMask = ExecutionSpeed | IgnoreTimerResolution,
            StateMask = 0, // control bit set, state bit clear = throttling explicitly OFF
        };
        try
        {
            SetProcessInformation(Process.GetCurrentProcess().Handle, ProcessPowerThrottling,
                ref state, (uint)Marshal.SizeOf<ProcessPowerThrottlingState>());
        }
        catch { }
    }
}
