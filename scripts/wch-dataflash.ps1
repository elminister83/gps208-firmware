param([string]$Port = 'COM4', [string]$Out = "$PSScriptRoot\..\local\gps208-dataflash.bin", [int]$Size = 2048)
# Sends ONLY "data read" (0xAB) requests. Nothing is erased or written.
# Run it while the chip is already in the bootloader (PB22 to GND).
function Read-Chunk([int]$addr, [int]$len) {
    $body = [byte[]](@(0xAB, 0x06, 0x00) + [BitConverter]::GetBytes([uint32]$addr) + [BitConverter]::GetBytes([uint16]$len))
    $sum = 0; foreach ($b in $body) { $sum = ($sum + $b) -band 0xFF }
    $frame = [byte[]](@(0x57, 0xAB) + $body + @($sum))
    $sp.DiscardInBuffer()
    $sp.Write($frame, 0, $frame.Length)
    $rx = [System.Collections.Generic.List[byte]]::new()
    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    while ($sw.Elapsed.TotalSeconds -lt 2) {
        Start-Sleep -Milliseconds 5
        while ($sp.BytesToRead -gt 0) { $rx.Add([byte]$sp.ReadByte()) }
        # reply: 55 AA AB code lenLo lenHi xx xx data... checksum
        if ($rx.Count -ge 7 -and $rx.Count -ge (7 + $rx[4] + 256 * $rx[5])) { break }
    }
    if ($rx.Count -lt 9 -or $rx[2] -ne 0xAB -or $rx[3] -ne 0) { throw "bad reply at address ${addr}: $([BitConverter]::ToString($rx.ToArray()))" }
    $n = $rx[4] + 256 * $rx[5] - 2
    if ($n -ne $len) { throw "address ${addr}: asked $len bytes, got $n" }
    $rx.GetRange(8, $n).ToArray()
}
function Read-All {
    $data = [System.Collections.Generic.List[byte]]::new()
    for ($a = 0; $a -lt $Size; $a += 58) { $data.AddRange([byte[]](Read-Chunk $a ([Math]::Min(58, $Size - $a)))) }
    , $data.ToArray()
}
$sp = [System.IO.Ports.SerialPort]::new($Port, 115200, 'None', 8, 'One')
try { $sp.Open() } catch { "Cannot open ${Port}: another program is probably using it."; return }
try {
    $first = Read-All
    $second = Read-All
} finally { $sp.Close() }
$null = New-Item -ItemType Directory -Force (Split-Path $Out)
[System.IO.File]::WriteAllBytes($Out, $first)
$same = [BitConverter]::ToString($first) -eq [BitConverter]::ToString($second)
$used = @($first | Where-Object { $_ -ne 0xFF -and $_ -ne 0 }).Count
"Read $($first.Length) bytes, two passes identical: $same, bytes not 00/FF: $used"
"Saved to $Out"
