// JsmHidHelper: owns one virtual mouse and one virtual keyboard (HIDMaestro) and feeds them with the input
// that JoyShockMapper sends over the named pipe \\.\pipe\JSM_HID_Input. Lives in the system tray.
//
// Wire format, 12 bytes little-endian: byte type, 3 bytes padding, int32 a, int32 b
//   1 MOVE    a = dx, b = dy
//   2 BUTTON  a = button index (0 left, 1 right, 2 middle, 3 back, 4 forward), b = 1 down / 0 up
//   3 WHEEL   a = detents (positive up)
//   4 KEY     a = HID keyboard usage, b = 1 down / 0 up   (usages 0xE0-0xE7 are the modifier keys)
//   6 QUIT    ask the helper to close (sent by JSM when it started the helper and is closing)

using System.Buffers.Binary;
using System.Diagnostics;
using System.IO.Pipes;
using System.Runtime.InteropServices;
using System.Security.AccessControl;
using System.Security.Principal;
using System.Windows.Forms;
using HIDMaestro;

namespace JsmHidHelper;

static class Program
{
    private const string PipeName = "JSM_HID_Input";
    private const string MouseProfileId = "logitech-g502-hero";
    private const string KeyboardProfileId = "keychron-q6";
    private const int MessageSize = 12;

    [STAThread]
    static int Main()
    {
        using var singleInstance = new Mutex(true, @"Global\JsmHidHelper", out bool isFirst);
        if (!isFirst)
            return 1; // already running: exit quietly (JSM may try to start it again)

        if (!new WindowsPrincipal(WindowsIdentity.GetCurrent()).IsInRole(WindowsBuiltInRole.Administrator))
        {
            MessageBox.Show("JSM HID Helper must run as administrator.", "JSM HID Helper",
                MessageBoxButtons.OK, MessageBoxIcon.Error);
            return 1;
        }

        // This is a latency-sensitive background app with no window. Stop Windows from treating it as
        // low-priority "efficiency mode" work, which causes occasional input delays.
        DisablePowerThrottling();
        try { Process.GetCurrentProcess().PriorityClass = ProcessPriorityClass.High; } catch { }

        Application.EnableVisualStyles();
        SynchronizationContext.SetSynchronizationContext(new WindowsFormsSynchronizationContext());
        var ui = SynchronizationContext.Current!;

        using var cts = new CancellationTokenSource();
        var menu = new ContextMenuStrip();
        var statusItem = new ToolStripMenuItem("Starting...") { Enabled = false };
        var latencyItem = new ToolStripMenuItem("Latency: no data yet") { Enabled = false };
        var exitItem = new ToolStripMenuItem("Exit");
        menu.Items.Add(statusItem);
        menu.Items.Add(latencyItem);
        menu.Items.Add(new ToolStripSeparator());
        menu.Items.Add(exitItem);

        using var tray = new NotifyIcon
        {
            Icon = System.Drawing.SystemIcons.Application,
            Text = "JSM HID Helper: starting",
            ContextMenuStrip = menu,
            Visible = true,
        };

        // Trim memory while idle (no input for a minute). Never trims while JSM is actively sending input.
        using var trimTimer = new System.Windows.Forms.Timer { Interval = 60000 };
        trimTimer.Tick += (_, _) =>
        {
            if (Environment.TickCount64 - Worker.LastInputTick > 60000) TrimMemory();
        };
        trimTimer.Start();

        void SetStatus(string text) => ui.Post(_ =>
        {
            statusItem.Text = text;
            string full = "JSM HID Helper: " + text;
            tray.Text = full.Length > 63 ? full[..63] : full; // NotifyIcon limit
        }, null);

        Thread? workerRef = null;
        int exiting = 0;
        void BeginExit()
        {
            if (Interlocked.Exchange(ref exiting, 1) != 0) return;
            exitItem.Enabled = false;
            SetStatus("Closing...");
            cts.Cancel();
            // Let the worker release the virtual devices cleanly, then quit.
            Task.Run(() =>
            {
                workerRef?.Join(15000);
                ui.Post(_ => Application.Exit(), null);
            });
        }

        void SetLatency(string text) => ui.Post(_ => latencyItem.Text = text, null);

        var worker = new Thread(() =>
        {
            try
            {
                Worker.Run(cts.Token, SetStatus, SetLatency, () => ui.Post(_ => BeginExit(), null));
            }
            catch (Exception e)
            {
                ui.Post(_ =>
                {
                    MessageBox.Show("JSM HID Helper stopped:\n\n" + e.Message, "JSM HID Helper",
                        MessageBoxButtons.OK, MessageBoxIcon.Error);
                    Application.Exit();
                }, null);
            }
        })
        { Name = "JsmHidWorker", Priority = ThreadPriority.Highest };
        workerRef = worker;
        worker.Start();

        exitItem.Click += (_, _) => BeginExit();

        Application.Run();
        tray.Visible = false;
        return 0;
    }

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

    // ---- the pipe server / HIDMaestro worker ----
    private static class Worker
    {
        // When the helper last received input over the pipe (used to trim memory only while it is idle).
        public static long LastInputTick = Environment.TickCount64;

        public static void Run(CancellationToken ct, Action<string> setStatus, Action<string> setLatency, Action requestExit)
        {
            using var ctx = new HMContext();
            ctx.LoadDefaultProfiles();
            setStatus("Installing / checking driver...");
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

            // Direct mode: JSM may ask over a second pipe for devices it can write to itself.
            using var direct = new DirectDevices(ctx);
            using var controlCts = CancellationTokenSource.CreateLinkedTokenSource(ct);
            var controlThread = new Thread(() =>
            {
                try { DirectControlServer.Run(direct, security, controlCts.Token); } catch { }
            })
            { Name = "JsmHidControl", IsBackground = true };
            controlThread.Start();

            TrimMemory(); // startup allocations are no longer needed

            var buf = new byte[4096];
            while (!ct.IsCancellationRequested)
            {
                setStatus("Waiting for JoyShockMapper");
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

                setStatus("JoyShockMapper connected");
                bool quit = false;
                long lastReport = Stopwatch.GetTimestamp();
                long reads = 0, catchUps = 0;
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
                        reads++;
                        LastInputTick = Environment.TickCount64;

                        int off = 0, moves = 0;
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
                                moves++;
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
                        if (moves > 1) catchUps++;

                        if (off > 0)
                        {
                            Buffer.BlockCopy(buf, off, buf, 0, have - off);
                            have -= off;
                        }

                        long now = Stopwatch.GetTimestamp();
                        if (now - lastReport >= 10 * Stopwatch.Frequency)
                        {
                            var (avgMs, maxMs, count) = input.TakeStats();
                            if (count > 0)
                                setLatency($"Report time (10 s): avg {avgMs:F2} ms, max {maxMs:F2} ms, caught up {catchUps}/{reads}");
                            catchUps = 0;
                            reads = 0;
                            lastReport = now;
                        }
                    }
                }
                catch (OperationCanceledException) { }
                catch (IOException) { }

                if (quit) requestExit();
                input.ReleaseAll(); // never leave a key or button stuck down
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

    private long _sumTicks, _maxTicks, _count;

    public (double AvgMs, double MaxMs, long Count) TakeStats()
    {
        double ms = 1000.0 / Stopwatch.Frequency;
        var result = _count == 0 ? (0.0, 0.0, 0L) : (_sumTicks * ms / _count, _maxTicks * ms, _count);
        _sumTicks = _maxTicks = _count = 0;
        return result;
    }

    public void Move(ref long dx, ref long dy)
    {
        if (dx == 0 && dy == 0) return;
        int x = (int)Math.Clamp(dx, int.MinValue, int.MaxValue);
        int y = (int)Math.Clamp(dy, int.MinValue, int.MaxValue);
        dx = 0;
        dy = 0;
        try
        {
            long t0 = Stopwatch.GetTimestamp();
            mouse.SubmitMouse(new HMMouseState { Buttons = _buttons, X = x, Y = y });
            long dt = Stopwatch.GetTimestamp() - t0;
            _sumTicks += dt;
            if (dt > _maxTicks) _maxTicks = dt;
            _count++;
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
