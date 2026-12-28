param([string]$Port = 'COM4', [int]$Seconds = 5)
# Sends ONLY "identify" (0xA1) and "read config" (0xA7). Nothing is erased or written.
# Run it while the chip is already in the bootloader (PB22 to GND).
function Send-Isp([byte[]]$body) {
    $sum = 0; foreach ($b in $body) { $sum = ($sum + $b) -band 0xFF }
    $frame = [byte[]](@(0x57, 0xAB) + $body + @($sum))
    $sp.DiscardInBuffer()
    $sp.Write($frame, 0, $frame.Length)
    $rx = [System.Collections.Generic.List[byte]]::new()
    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    while ($sw.Elapsed.TotalSeconds -lt $Seconds) {
        Start-Sleep -Milliseconds 20
        while ($sp.BytesToRead -gt 0) { $rx.Add([byte]$sp.ReadByte()) }
        # reply: 55 AA cmd code lenLo lenHi data... checksum
        if ($rx.Count -ge 7 -and $rx.Count -ge (7 + $rx[4] + 256 * $rx[5])) { break }
    }
    [BitConverter]::ToString($rx.ToArray()).Replace('-', ' ')
}
$identify = [byte[]](@(0xA1, 0x12, 0x00, 0x00, 0x00) + [System.Text.Encoding]::ASCII.GetBytes('MCU ISP & WCH.CN'))
$sp = [System.IO.Ports.SerialPort]::new($Port, 115200, 'None', 8, 'One')
try { $sp.Open() } catch { "Cannot open ${Port}: another program is probably using it."; return }
try {
    "identify:    $(Send-Isp $identify)"
    "read config: $(Send-Isp ([byte[]](0xA7, 0x02, 0x00, 0x1F, 0x00)))"
} finally { $sp.Close() }
