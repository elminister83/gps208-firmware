# Ascolto passivo della linea tra chip di controllo e U4. Non trasmette nulla.
# Uso:  .\ascolta-poe.ps1                      prova piu' velocita', 20 s ciascuna
#       .\ascolta-poe.ps1 -Baud 9600 -Seconds 120
param(
    [string]$Port = 'COM4',
    [int[]]$Baud = @(9600, 19200, 38400, 57600, 115200),
    [int]$Seconds = 20
)

$log = Join-Path $PSScriptRoot ('poe-{0:yyyyMMdd-HHmmss}.log' -f (Get-Date))

function Write-Line($text) {
    Write-Host $text
    Add-Content -Path $log -Value $text
}

foreach ($b in $Baud) {
    $sp = [System.IO.Ports.SerialPort]::new($Port, $b, 'None', 8, 'One')
    try {
        $sp.Open()
    } catch {
        Write-Host "Non riesco ad aprire $Port (chiudi altri terminali): $($_.Exception.Message)"
        exit 1
    }
    try {
        Write-Line "=== $b baud, $Seconds s ==="
        $sp.DiscardInBuffer()
        $clock = [System.Diagnostics.Stopwatch]::StartNew()
        $total = 0
        while ($clock.Elapsed.TotalSeconds -lt $Seconds) {
            if ($sp.BytesToRead -gt 0) {
                # aspetta una breve pausa per tenere insieme un messaggio
                do { $n = $sp.BytesToRead; Start-Sleep -Milliseconds 20 } while ($sp.BytesToRead -gt $n -and $sp.BytesToRead -lt 256)
                $buf = [byte[]]::new($sp.BytesToRead)
                $read = $sp.Read($buf, 0, $buf.Length)
                $total += $read
                $hex = ($buf[0..($read - 1)] | ForEach-Object { '{0:X2}' -f $_ }) -join ' '
                Write-Line ('{0,8:N3}  [{1,3}]  {2}' -f $clock.Elapsed.TotalSeconds, $read, $hex)
            } else {
                Start-Sleep -Milliseconds 5
            }
        }
        Write-Line "--- $total byte a $b baud"
    } finally {
        $sp.Close()
    }
}
Write-Host "Salvato in $log"
