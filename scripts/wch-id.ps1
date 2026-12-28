param([string]$Port = 'COM4', [int]$Seconds = 30)
# Sends ONLY the WCH bootloader "identify" command (0xA1). Nothing is erased or written.
$body = [System.Collections.Generic.List[byte]]::new()
$body.AddRange([byte[]](0xA1, 0x12, 0x00, 0x00, 0x00))
$body.AddRange([System.Text.Encoding]::ASCII.GetBytes('MCU ISP & WCH.CN'))
$sum = 0; foreach ($b in $body) { $sum = ($sum + $b) -band 0xFF }
$frame = [byte[]](@(0x57, 0xAB) + $body.ToArray() + @($sum))

$sp = [System.IO.Ports.SerialPort]::new($Port, 115200, 'None', 8, 'One')
try { $sp.Open() } catch { "Cannot open ${Port}: another program is probably using it. Test not run."; return }
try {
    "Sending identify request for $Seconds s: power the switch on now."
    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    $rx = [System.Collections.Generic.List[byte]]::new()
    while ($sw.Elapsed.TotalSeconds -lt $Seconds) {
        $sp.Write($frame, 0, $frame.Length)
        Start-Sleep -Milliseconds 5
        while ($sp.BytesToRead -gt 0) { $rx.Add([byte]$sp.ReadByte()) }
        # Search only the newest bytes, so the send rate does not drop as the log grows
        $n = [Math]::Min(64, $rx.Count)
        $hex = if ($n) { [BitConverter]::ToString($rx.GetRange($rx.Count - $n, $n).ToArray()).Replace('-', ' ') } else { '' }
        if ($hex -match '55 AA A1 00 02 00 ([0-9A-F]{2}) ([0-9A-F]{2})') {
            "REPLY: chip id 0x$($Matches[1]), device type 0x$($Matches[2])"
            return
        }
    }
    "No bootloader reply. Bytes received: $($rx.Count)"
    if ($rx.Count) { -join ($rx | ForEach-Object { if (($_ -ge 32 -and $_ -lt 127) -or $_ -eq 10) { [char]$_ } else { '.' } }) }
} finally { $sp.Close() }
