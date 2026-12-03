// JsmHidHelper: owns one virtual mouse and one virtual keyboard (HIDMaestro) and feeds them with the input
// that JoyShockMapper sends over the named pipe \\.\pipe\JSM_HID_Input.
//
// Wire format, 12 bytes little-endian: byte type, 3 bytes padding, int32 a, int32 b
//   1 MOVE    a = dx, b = dy
//   2 BUTTON  a = button index (0 left, 1 right, 2 middle, 3 back, 4 forward), b = 1 down / 0 up
//   3 WHEEL   a = detents (positive up)
//   4 KEY     a = HID keyboard usage, b = 1 down / 0 up   (usages 0xE0-0xE7 are the modifier keys)

using System.Buffers.Binary;
using System.IO.Pipes;
using System.Security.AccessControl;
using System.Security.Principal;
using HIDMaestro;

const string PipeName = "JSM_HID_Input";
const string MouseProfileId = "logitech-g502-hero";
const string KeyboardProfileId = "keychron-q6";

Console.WriteLine("JsmHidHelper: virtual keyboard and mouse for JoyShockMapper");

if (!new WindowsPrincipal(WindowsIdentity.GetCurrent()).IsInRole(WindowsBuiltInRole.Administrator))
{
    Console.WriteLine("This program must run as administrator.");
    return 1;
}

using var cts = new CancellationTokenSource();
Console.CancelKeyPress += (_, e) => { e.Cancel = true; cts.Cancel(); };

using var ctx = new HMContext();
ctx.LoadDefaultProfiles();
Console.Write("Installing / checking the HIDMaestro driver... ");
ctx.InstallDriver();
Console.WriteLine("OK");

var mouseProfile = ctx.GetProfile(MouseProfileId)
    ?? throw new InvalidOperationException($"HIDMaestro has no profile '{MouseProfileId}'.");
var keyboardProfile = ctx.GetProfile(KeyboardProfileId)
    ?? throw new InvalidOperationException($"HIDMaestro has no profile '{KeyboardProfileId}'.");

using var mouse = ctx.CreateController(mouseProfile, "jsm-mouse");
using var keyboard = ctx.CreateController(keyboardProfile, "jsm-keyboard");
var input = new VirtualInput(mouse, keyboard);
Console.WriteLine("Virtual mouse and keyboard created. Waiting for JoyShockMapper (Ctrl+C to quit).");

// Only the current user (and SYSTEM) may connect, never the network.
var me = WindowsIdentity.GetCurrent().User!;
var security = new PipeSecurity();
security.AddAccessRule(new PipeAccessRule(new SecurityIdentifier(WellKnownSidType.NetworkSid, null),
    PipeAccessRights.FullControl, AccessControlType.Deny));
security.AddAccessRule(new PipeAccessRule(me, PipeAccessRights.ReadWrite, AccessControlType.Allow));
security.AddAccessRule(new PipeAccessRule(new SecurityIdentifier(WellKnownSidType.LocalSystemSid, null),
    PipeAccessRights.FullControl, AccessControlType.Allow));

while (!cts.IsCancellationRequested)
{
    using var server = NamedPipeServerStreamAcl.Create(PipeName, PipeDirection.In, 1,
        PipeTransmissionMode.Byte, PipeOptions.Asynchronous, 65536, 0, security);
    try
    {
        await server.WaitForConnectionAsync(cts.Token);
    }
    catch (OperationCanceledException)
    {
        break;
    }

    Console.WriteLine("JoyShockMapper connected.");
    try
    {
        var buf = new byte[12];
        while (!cts.IsCancellationRequested)
        {
            int got = 0;
            while (got < buf.Length)
            {
                int n = await server.ReadAsync(buf.AsMemory(got, buf.Length - got), cts.Token);
                if (n == 0) goto disconnected;
                got += n;
            }
            input.Apply(buf[0],
                BinaryPrimitives.ReadInt32LittleEndian(buf.AsSpan(4)),
                BinaryPrimitives.ReadInt32LittleEndian(buf.AsSpan(8)));
        }
    }
    catch (OperationCanceledException) { }
    catch (IOException) { }

disconnected:
    input.ReleaseAll(); // never leave a key or button stuck down
    Console.WriteLine("JoyShockMapper disconnected.");
}

input.ReleaseAll();
Console.WriteLine("Bye.");
return 0;

sealed class VirtualInput(HMController mouse, HMController keyboard)
{
    private HMMouseButtons _buttons = HMMouseButtons.None;
    private HMKeyModifiers _modifiers = HMKeyModifiers.None;
    private readonly List<HMKey> _keys = new();

    public void Apply(byte type, int a, int b)
    {
        try
        {
            switch (type)
            {
                case 1: // move
                    mouse.SubmitMouse(new HMMouseState { Buttons = _buttons, X = a, Y = b });
                    break;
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
            Console.WriteLine($"Submit failed: {e.Message}");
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
            Console.WriteLine($"Release failed: {e.Message}");
        }
    }
}
