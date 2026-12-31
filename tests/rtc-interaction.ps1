# Dot-sourced by the rtc-interaction lab. Only queue messages on our two
# child windows. Do not move the cursor, take foreground focus or send keys globally.
Add-Type -TypeDefinition @'
using System;
using System.Diagnostics;
using System.Runtime.InteropServices;
public static class CanvasReplay {
    [StructLayout(LayoutKind.Sequential)] struct Rect { public int left, top, right, bottom; }
    [StructLayout(LayoutKind.Sequential)] struct Point { public int x, y; }
    [DllImport("user32.dll")] static extern uint GetWindowThreadProcessId(IntPtr hwnd, out uint pid);
    [DllImport("user32.dll")] static extern bool GetClientRect(IntPtr hwnd, out Rect rect);
    [DllImport("user32.dll")] static extern bool ClientToScreen(IntPtr hwnd, ref Point p);
    [DllImport("user32.dll")] static extern uint GetDpiForWindow(IntPtr hwnd);
    [DllImport("user32.dll")] static extern IntPtr SetThreadDpiAwarenessContext(IntPtr ctx);
    [DllImport("user32.dll")] static extern bool PostMessageW(IntPtr hwnd, uint msg, UIntPtr key, IntPtr data);

    public static void Post(Process child, uint message, uint key = 0, int data = 0) {
        IntPtr window = child.MainWindowHandle;
        if (child.HasExited || GetWindowThreadProcessId(window, out var owner) == 0 || owner != child.Id ||
            !PostMessageW(window, message, (UIntPtr)key, (IntPtr)data))
            throw new InvalidOperationException("Could not post to the test window");
    }

    public static int Position(Process viewer, double u, double v, bool screen = false) {
        IntPtr hwnd = viewer.MainWindowHandle;
        var previous = SetThreadDpiAwarenessContext((IntPtr)(-4)); // per-monitor v2
        try {
            double scale = GetDpiForWindow(hwnd) / 96.0;
            if (!GetClientRect(hwnd, out var rc) || scale <= 0) throw new InvalidOperationException();
            double height = rc.bottom - 140 * scale;
            double fit = Math.Min(rc.right / 1920.0, height / 1080.0);
            var p = new Point {
                x = (int)(rc.right / 2.0 + (u - .5) * 1920 * fit),
                y = (int)(60 * scale + height / 2 + (v - .5) * 1080 * fit)
            };
            if (screen && !ClientToScreen(hwnd, ref p)) throw new InvalidOperationException();
            return (p.y << 16) | (p.x & 65535);
        } finally { SetThreadDpiAwarenessContext(previous); }
    }
}
'@

# Read only the new rows of the flushed trace. The input timestamp comes
# from the Viewer window procedure, never from this polling loop.
function Wait-CanvasEvent($Log, [string]$Event, [long]$Sequence = 0, [int]$Limit = 3000) {
    $timer = [Diagnostics.Stopwatch]::StartNew()
    do {
        while ($null -ne ($line = $Log.reader.ReadLine())) {
            $row = $line | ConvertFrom-Csv -Header $Log.header
            if ($row.event -eq $Event -and (!$Sequence -or [long]$row.seq -eq $Sequence)) { return $row }
        }
        Assert-VideoRunning $sender $receiver
        [Threading.Thread]::Sleep(3)
    } while ($timer.ElapsedMilliseconds -lt $Limit)
    if ($Event -ne 'visible') { throw "Timeout waiting for $Event in $($Log.path)" }
}

function Send-CanvasClick([int]$Point) {
    [CanvasReplay]::Post($receiver.process, 0x201, 1, $Point) # WM_LBUTTONDOWN
    [CanvasReplay]::Post($receiver.process, 0x202, 0, $Point)
}

function Invoke-CanvasClicks {
    $null = Wait-CanvasEvent $viewerLog grant
    for ($i = 0; $i -lt 200; ++$i) {
        # Visit every cell of a 20 x 10 grid in a deterministic permutation.
        $cell = ($i * 73) % 200
        $point = [CanvasReplay]::Position($receiver.process, ($cell % 20 + .5) / 20, ([Math]::Floor($cell / 20) + .5) / 10)
        Send-CanvasClick $point
        $click = Wait-CanvasEvent $viewerLog down
        $null = Wait-CanvasEvent $viewerLog visible $click.seq $timeoutMs
    }
}

function Start-CanvasDrag {
    [CanvasReplay]::Post($receiver.process, 0x100, 16, 1) # Shift down
    [CanvasReplay]::Post($receiver.process, 0x201, 5, [CanvasReplay]::Position($receiver.process, .2, .3))
    $held = Wait-CanvasEvent $hostLog down
    if ($held.keys -ne '1' -or $held.buttons -ne '1') { throw 'Shift + button did not reach Host' }
    $held
}

function Invoke-CanvasRecovery {
    $grant = Wait-CanvasEvent $viewerLog grant
    Wait-RtcPanel $receiver '画布可控'
    $held = Start-CanvasDrag
    [CanvasReplay]::Post($receiver.process, 0x200, 5, [CanvasReplay]::Position($receiver.process, .8, .7))
    $drag = Wait-CanvasEvent $hostLog move
    if ($drag.buttons -ne '1' -or [int]$drag.x -le [int]$held.x -or [int]$drag.y -le [int]$held.y) {
        throw 'Motion did not drag the canvas'
    }
    [CanvasReplay]::Post($receiver.process, 8) # WM_KILLFOCUS
    $clear = Wait-CanvasEvent $hostLog clear
    if ($clear.keys -ne '0' -or $clear.buttons -ne '0') { throw 'Stuck input after focus loss' }

    [CanvasReplay]::Post($receiver.process, 7) # WM_SETFOCUS
    [CanvasReplay]::Post($receiver.process, 0x102, 65, 1) # WM_CHAR 'A'
    $text = Wait-CanvasEvent $hostLog text
    if ($text.characters -ne '1') { throw 'Text was not applied' }
    if (!(Wait-CanvasEvent $viewerLog visible $text.seq)) { throw 'Text response missing from video' }
    [CanvasReplay]::Post($receiver.process, 0x20a, (120 -shl 16), [CanvasReplay]::Position($receiver.process, .5, .5, $true))
    $wheel = Wait-CanvasEvent $hostLog wheel
    if (!(Wait-CanvasEvent $viewerLog visible $wheel.seq)) { throw 'Wheel response missing from video' }

    $null = Start-CanvasDrag
    [CanvasReplay]::Post($sender.process, 0x100, 0x77, 1) # revoke
    $revoked = Wait-CanvasEvent $hostLog revoke
    if ($revoked.keys -ne '0' -or $revoked.buttons -ne '0') { throw 'Stuck input after revoke' }
    $null = Wait-CanvasEvent $viewerLog revoke
    Wait-RtcPanel $receiver '已连接 · 只读'
    Send-CanvasClick ([CanvasReplay]::Position($receiver.process, .5, .5))
    Start-Sleep -Milliseconds 100
    [CanvasReplay]::Post($sender.process, 0x100, 0x77, 1)
    $again = Wait-CanvasEvent $viewerLog grant
    if ($again.epoch -eq $grant.epoch) { throw 'Reused authorization' }
    $held = Start-CanvasDrag # caller disconnects Viewer without key-up or button-up
    if ($held.epoch -ne $again.epoch) { throw 'Accepted click from revoked epoch' }
}
