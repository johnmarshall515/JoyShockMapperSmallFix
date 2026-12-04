// JsmHidHelper: owns the virtual keyboard and mouse devices (HIDMaestro) for JoyShockMapper. Runs hidden, with no
// window and no tray icon. JSM starts it and closes it (HID_HELPER = ON in JSM's OnStartup.txt), or you can close
// it yourself by running  JsmHidHelper.exe --quit
//
// Two pipes:
//   \\.\pipe\JSM_HID_Input    the normal path: JSM sends input here and the helper plays it on its virtual devices.
//   \\.\pipe\JSM_HID_Control  direct mode (see DirectDevices.cs), plus 'Q' = quit.
//
// Input pipe wire format, 12 bytes little-endian: byte type, 3 bytes padding, int32 a, int32 b
//   1 MOVE    a = dx, b = dy
//   2 BUTTON  a = button index (0 left, 1 right, 2 middle, 3 back, 4 forward), b = 1 down / 0 up
//   3 WHEEL   a = detents (positive up)
//   4 KEY     a = HID keyboard usage, b = 1 down / 0 up   (usages 0xE0-0xE7 are the modifier keys)
//   6 QUIT    close the helper

using System.Buffers.Binary;
using System.Diagnostics;
using System.IO.Pipes;
using System.Runtime.InteropServices;
using System.Security.AccessControl;
using System.Security.Principal;
using HIDMaestro;

namespace JsmHidHelper;

static class Program
{
    private const string PipeName = "JSM_HID_Input";
    private const string MouseProfileId = "logitech-g502-hero";
    private const string KeyboardProfileId = "keychron-q6";
    private const int MessageSize = 12;

    static int Main(string[] args)
    {
        if (args.Contains("--quit"))
            return AskRunningHelperToQuit();

        using var singleInstance = new Mutex(true, @"Global\JsmHidHelper", out bool isFirst);
        if (!isFirst)
            return 1; // already running: exit quietly (JSM may try to start it again)

        if (!new WindowsPrincipal(WindowsIdentity.GetCurrent()).IsInRole(WindowsBuiltInRole.Administrator))
        {
            Fatal("JSM HID Helper must run as administrator.");
            return 1;
        }

        // This is a latency-sensitive background program with no window. Stop Windows from treating it as
        // low-priority "efficiency mode" work, which causes occasional input delays.
        DisablePowerThrottling();
        try { Process.GetCurrentProcess().PriorityClass = ProcessPriorityClass.High; } catch { }
        Thread.CurrentThread.Priority = ThreadPriority.Highest;

        using var cts = new CancellationTokenSource();
        try
        {
            Worker.Run(cts.Token, () => cts.Cancel());
        }
        catch (Exception e)
        {
            Fatal("JSM HID Helper stopped:\n\n" + e.Message);
            return 1;
        }
        return 0;
    }

    // Used by "JsmHidHelper.exe --quit": ask the running helper to close.
    private static int AskRunningHelperToQuit()
    {
        try
        {
            using var client = new NamedPipeClientStream(".", "JSM_HID_Control", PipeDirection.InOut);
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

    [DllImport("user32.dll", CharSet = CharSet.Unicode)]
    private static extern int MessageBoxW(IntPtr window, string text, string caption, uint type);

    private static void Fatal(string message) => MessageBoxW(IntPtr.Zero, message, "JSM HID Helper", 0x10 /* error icon */);

    // ---- memory trimming ----
    [DllImport("kernel32.dll")]
    private static extern bool SetProcessWorkingSetSize(IntPtr process, IntPtr minimum, IntPtr maximum);

    // Ask Windows to move this process's idle pages out of RAM. They come back on demand. Called only at startup,
    // after a disconnect, and while no input has arrived for a minute, never while input is flowing.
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

    // ---- the pipe servers / HIDMaestro worker ----
    private static class Worker
    {
        // When the helper last received input over the pipe (used to trim memory only while it is idle).
        private static long _lastInputTick = Environment.TickCount64;

        public static void Run(CancellationToken ct, Action requestExit)
        {
            using var ctx = new HMContext();
            ctx.LoadDefaultProfiles();
            ctx.InstallDriver();

            var mouseProfile = ctx.GetProfile(MouseProfileId)
                ?? throw new InvalidOperationException($"HIDMaestro has no profile '{MouseProfileId}'.");
            var keyboardProfile = ctx.GetProfile(KeyboardProfileId)
                ?? throw new InvalidOperationException($"HIDMaestro has no profile '{KeyboardProfileId}'.");

            using var mouse = ctx.CreateController(mouseProfile, "jsm-mouse");
            using var keyboard = ctx.CreateController(keyboardProfile, "jsm-keyboard");
            var input = new VirtualInput(mouse, keyboard);
            input.ReleaseAll(); // warm up the report path now so the first real movement is not slowed by JIT

            // Only the current user (and SYSTEM) may connect, never the network.
            var me = WindowsIdentity.GetCurrent().User!;
            var security = new PipeSecurity();
            security.AddAccessRule(new PipeAccessRule(new SecurityIdentifier(WellKnownSidType.NetworkSid, null),
                PipeAccessRights.FullControl, AccessControlType.Deny));
            security.AddAccessRule(new PipeAccessRule(me, PipeAccessRights.ReadWrite, AccessControlType.Allow));
            security.AddAccessRule(new PipeAccessRule(new SecurityIdentifier(WellKnownSidType.LocalSystemSid, null),
                PipeAccessRights.FullControl, AccessControlType.Allow));

            // Direct mode and the quit command arrive on a second pipe.
            using var direct = new DirectDevices(ctx);
            using var controlCts = CancellationTokenSource.CreateLinkedTokenSource(ct);
            var controlThread = new Thread(() =>
            {
                try { DirectControlServer.Run(direct, security, controlCts.Token, requestExit); } catch { }
            })
            { Name = "JsmHidControl", IsBackground = true };
            controlThread.Start();

            // Trim memory whenever no input has arrived for a minute.
            using var trimTimer = new Timer(_ =>
            {
                if (Environment.TickCount64 - Volatile.Read(ref _lastInputTick) > 60000) TrimMemory();
            }, null, 60000, 60000);

            TrimMemory(); // startup allocations are no longer needed

            var buf = new byte[4096];
            while (!ct.IsCancellationRequested)
            {
                using var server = NamedPipeServerStreamAcl.Create(PipeName, PipeDirection.In, 1,
                    PipeTransmissionMode.Byte, PipeOptions.Asynchronous, 65536, 0, security);
                try
                {
                    server.WaitForConnectionAsync(ct).GetAwaiter().GetResult();
                }
                catch (OperationCanceledException)
                {
                    break;
                }

                bool quit = false;
                try
                {
                    int have = 0;
                    while (!ct.IsCancellationRequested && !quit)
                    {
                        // Read whatever is waiting (many messages at once). While the helper keeps up this is
                        // one message per read and adds no delay. If the system ever stalls it, the movement
                        // that piled up is delivered at once instead of being replayed late.
                        int n = server.ReadAsync(buf, have, buf.Length - have, ct).GetAwaiter().GetResult();
                        if (n == 0) break;
                        have += n;
                        Volatile.Write(ref _lastInputTick, Environment.TickCount64);

                        int off = 0;
                        long dx = 0, dy = 0;
                        while (have - off >= MessageSize)
                        {
                            byte type = buf[off];
                            int a = BinaryPrimitives.ReadInt32LittleEndian(buf.AsSpan(off + 4));
                            int b = BinaryPrimitives.ReadInt32LittleEndian(buf.AsSpan(off + 8));
                            off += MessageSize;

                            if (type == 1)
                            {
                                dx += a; // merge consecutive movement into one report
                                dy += b;
                            }
                            else if (type == 6)
                            {
                                quit = true;
                                break;
                            }
                            else
                            {
                                input.Move(ref dx, ref dy); // keep ordering: movement before the click or key
                                input.Apply(type, a, b);
                            }
                        }
                        input.Move(ref dx, ref dy);

                        if (off > 0)
                        {
                            Buffer.BlockCopy(buf, off, buf, 0, have - off);
                            have -= off;
                        }
                    }
                }
                catch (OperationCanceledException) { }
                catch (IOException) { }

                input.ReleaseAll(); // never leave a key or button stuck down
                if (quit)
                {
                    requestExit();
                    break;
                }
                TrimMemory();
            }

            input.ReleaseAll();
            controlCts.Cancel();
            controlThread.Join(3000);
        }
    }
}

sealed class VirtualInput(HMController mouse, HMController keyboard)
{
    private HMMouseButtons _buttons = HMMouseButtons.None;
    private HMKeyModifiers _modifiers = HMKeyModifiers.None;
    private readonly List<HMKey> _keys = new();

    public void Move(ref long dx, ref long dy)
    {
        if (dx == 0 && dy == 0) return;
        int x = (int)Math.Clamp(dx, int.MinValue, int.MaxValue);
        int y = (int)Math.Clamp(dy, int.MinValue, int.MaxValue);
        dx = 0;
        dy = 0;
        try
        {
            mouse.SubmitMouse(new HMMouseState { Buttons = _buttons, X = x, Y = y });
        }
        catch (Exception e)
        {
            Debug.WriteLine($"Move failed: {e.Message}");
        }
    }

    public void Apply(byte type, int a, int b)
    {
        try
        {
            switch (type)
            {
                case 2: // button
                    if (a is < 0 or > 15) return;
                    var bit = (HMMouseButtons)(1u << a);
                    _buttons = b != 0 ? _buttons | bit : _buttons & ~bit;
                    mouse.SubmitMouse(new HMMouseState { Buttons = _buttons });
                    break;
                case 3: // wheel
                    mouse.SubmitMouse(new HMMouseState { Buttons = _buttons, Wheel = a });
                    break;
                case 4: // key
                    if (a is < 1 or > 0xFF) return;
                    SetKey((byte)a, b != 0);
                    break;
            }
        }
        catch (Exception e)
        {
            Debug.WriteLine($"Submit failed: {e.Message}");
        }
    }

    private void SetKey(byte usage, bool down)
    {
        if (usage >= 0xE0 && usage <= 0xE7)
        {
            var bit = (HMKeyModifiers)(1 << (usage - 0xE0));
            _modifiers = down ? _modifiers | bit : _modifiers & ~bit;
        }
        else
        {
            var key = (HMKey)usage;
            if (down)
            {
                if (!_keys.Contains(key)) _keys.Add(key);
            }
            else
            {
                _keys.Remove(key);
            }
        }
        keyboard.SubmitKeyboard(_modifiers, _keys.ToArray());
    }

    public void ReleaseAll()
    {
        try
        {
            _buttons = HMMouseButtons.None;
            _modifiers = HMKeyModifiers.None;
            _keys.Clear();
            mouse.SubmitMouse(new HMMouseState());
            keyboard.SubmitKeyboard(HMKeyModifiers.None, ReadOnlySpan<HMKey>.Empty);
        }
        catch (Exception e)
        {
            Debug.WriteLine($"Release failed: {e.Message}");
        }
    }
}
