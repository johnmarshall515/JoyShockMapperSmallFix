// The virtual devices, and the control pipe JSM talks to.
//
// JoyShockMapper writes its mouse and keyboard reports straight into HIDMaestro's shared memory itself, so no input
// has to pass through this helper. The helper's only jobs are:
//   1. create two plain virtual devices (a mouse and a keyboard with simple standard report layouts), and
//   2. loosen the permissions on the four kernel objects JSM needs, because HIDMaestro creates them so that only
//      administrators can write to them, and JSM does not run as administrator.
// JSM asks for the device indices over the control pipe \\.\pipe\JSM_HID_Control and gets them back.
//
// The report layouts and the permission fix follow the FlexInput project (MIT license), which does the same.

using System.IO.Pipes;
using System.Runtime.InteropServices;
using System.Security.AccessControl;
using HIDMaestro;

namespace JsmHidHelper;

sealed class DirectDevices : IDisposable
{
    // 7-byte relative mouse report, no report ID:
    //   [buttons(5 bits)+padding, X int16 LE, Y int16 LE, wheel int8, horizontal wheel int8]
    private const string MouseDescriptor =
        "05010902a1010901a1000509190129051500250175019505810275039501810305010930093116018026ff7f75109502810609381581257f750895018106050c0a38021581257f750895018106c0c0";

    // 8-byte boot-style keyboard report, no report ID: [modifiers, reserved, key1..key6]
    private const string KeyboardDescriptor =
        "05010906a101050719e029e7150025017501950881029501750881030507190029ff150026ff00750895068100c0";

    private readonly HMContext _ctx;
    private readonly object _lock = new();
    private HMController? _mouse;
    private HMController? _keyboard;

    public DirectDevices(HMContext ctx) => _ctx = ctx;

    /// <summary>Creates the devices on first use. Status 0 = ready; anything else = failed.</summary>
    public (int Status, int MouseIndex, int KeyboardIndex) Ensure()
    {
        lock (_lock)
        {
            try
            {
                if (_mouse == null || _keyboard == null)
                {
                    var mouseProfile = new HMProfileBuilder()
                        .Id("jsm-direct-mouse").Name("JSM Virtual Mouse").Vendor("JoyShockMapper")
                        .Vid(0x1209).Pid(0x4A50)
                        .ProductString("JSM Virtual Mouse").ManufacturerString("JoyShockMapper")
                        .Type("mouse").Connection("usb")
                        .DescriptorHex(MouseDescriptor).InputReportSize(7)
                        .Build();
                    var keyboardProfile = new HMProfileBuilder()
                        .Id("jsm-direct-keyboard").Name("JSM Virtual Keyboard").Vendor("JoyShockMapper")
                        .Vid(0x1209).Pid(0x4A51)
                        .ProductString("JSM Virtual Keyboard").ManufacturerString("JoyShockMapper")
                        .Type("keyboard").Connection("usb")
                        .DescriptorHex(KeyboardDescriptor).InputReportSize(8)
                        .Build();

                    _mouse = _ctx.CreateController(mouseProfile, "jsm-direct-mouse");
                    _keyboard = _ctx.CreateController(keyboardProfile, "jsm-direct-keyboard");
                    LoosenPermissions(_mouse);
                    LoosenPermissions(_keyboard);
                }
                return (0, _mouse.TransportIndex, _keyboard.TransportIndex);
            }
            catch (Exception e)
            {
                System.Diagnostics.Debug.WriteLine("Direct devices failed: " + e);
                return (1, 0, 0);
            }
        }
    }

    public void Dispose()
    {
        lock (_lock)
        {
            _mouse?.Dispose();
            _keyboard?.Dispose();
            _mouse = null;
            _keyboard = null;
        }
    }

    // ---- permissions ----

    // Local System, Administrators and LocalService (the driver host) keep full access; Authenticated Users get
    // read/write so a normal, non-elevated program can use the objects; the Low integrity label lets a normal
    // program write to an object an elevated program created.
    private const string Sddl = "D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;LS)(A;;GA;;;AU)S:(ML;;NW;;;LW)";

    private const uint WriteDac = 0x00040000;
    private const uint WriteOwner = 0x00080000;
    private const uint DaclSecurityInformation = 0x4;
    private const uint LabelSecurityInformation = 0x10;

    private static void LoosenPermissions(HMController controller)
    {
        int i = controller.TransportIndex;
        string[] names =
        {
            $@"Global\HIDMaestroInput{i}",
            $@"Global\HIDMaestroInputEvent{i}",
            $@"Global\HIDMaestroInputAck{i}",
            $@"Global\HIDMaestroInputAckEvent{i}",
        };

        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(Sddl, 1, out IntPtr sd, out _))
            throw new InvalidOperationException("Could not build the security descriptor.");
        try
        {
            foreach (var name in names)
            {
                // The names are a mix of sections and events: try each kind.
                IntPtr h = OpenFileMappingW(WriteDac | WriteOwner, false, name);
                if (h == IntPtr.Zero) h = OpenEventW(WriteDac | WriteOwner, false, name);
                if (h == IntPtr.Zero)
                    throw new InvalidOperationException($"Could not open {name} (error {Marshal.GetLastWin32Error()}).");
                try
                {
                    if (!SetKernelObjectSecurity(h, DaclSecurityInformation | LabelSecurityInformation, sd))
                        throw new InvalidOperationException(
                            $"Could not change permissions on {name} (error {Marshal.GetLastWin32Error()}).");
                }
                finally
                {
                    CloseHandle(h);
                }
            }
        }
        finally
        {
            LocalFree(sd);
        }
    }

    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    private static extern IntPtr OpenFileMappingW(uint access, bool inherit, string name);

    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    private static extern IntPtr OpenEventW(uint access, bool inherit, string name);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool CloseHandle(IntPtr handle);

    [DllImport("kernel32.dll")]
    private static extern IntPtr LocalFree(IntPtr mem);

    [DllImport("advapi32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    private static extern bool ConvertStringSecurityDescriptorToSecurityDescriptorW(
        string sddl, uint revision, out IntPtr securityDescriptor, out uint size);

    [DllImport("advapi32.dll", SetLastError = true)]
    private static extern bool SetKernelObjectSecurity(IntPtr handle, uint securityInformation, IntPtr securityDescriptor);
}

/// <summary>The control pipe: JSM asks here for the direct-mode devices ('D'), and --quit closes the helper ('Q').</summary>
static class DirectControlServer
{
    private const string PipeName = "JSM_HID_Control";

    // Used by "JsmHidHelper.exe --quit": ask the running helper to close.
    public static int AskRunningHelperToQuit()
    {
        try
        {
            using var client = new NamedPipeClientStream(".", PipeName, PipeDirection.InOut);
            client.Connect(3000);
            client.WriteByte((byte)'Q');
            client.Flush();
            return 0;
        }
        catch
        {
            return 1; // not running
        }
    }

    public static void Run(DirectDevices direct, PipeSecurity security, CancellationToken ct, Action requestExit)
    {
        var request = new byte[1];
        while (!ct.IsCancellationRequested)
        {
            using var server = NamedPipeServerStreamAcl.Create(PipeName, PipeDirection.InOut, 1,
                PipeTransmissionMode.Byte, PipeOptions.Asynchronous, 64, 64, security);
            try
            {
                server.WaitForConnectionAsync(ct).GetAwaiter().GetResult();
                int n = server.ReadAsync(request, 0, 1, ct).GetAwaiter().GetResult();
                if (n == 1 && request[0] == (byte)'Q')
                {
                    requestExit(); // "JsmHidHelper.exe --quit"
                }
                else if (n == 1 && request[0] == (byte)'D')
                {
                    var (status, mouse, keyboard) = direct.Ensure();
                    var reply = new byte[12];
                    BitConverter.TryWriteBytes(reply.AsSpan(0, 4), status);
                    BitConverter.TryWriteBytes(reply.AsSpan(4, 4), mouse);
                    BitConverter.TryWriteBytes(reply.AsSpan(8, 4), keyboard);
                    server.Write(reply, 0, reply.Length);
                    server.Flush();
                    server.WaitForPipeDrain();
                    Program.TrimMemory();
                }
            }
            catch (OperationCanceledException)
            {
                break;
            }
            catch (IOException)
            {
                // client went away; wait for the next one
            }
        }
    }
}
