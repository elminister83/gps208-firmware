# The serial console over the 4-hole header (115200 8N1), firmware 0.9.0 or later.
# Only the password, the network and a restart are set from here; the rest is on the web page.
# Use:  .\gps208-serial.ps1                          terminal: type the commands, "exit" to leave
#       .\gps208-serial.ps1 -Command "status"         a single command
# Same password as the web page. It must be changed at the first sign-in (admin).
param(
    [string]$Port = 'COM4',
    [string]$Command,
    [securestring]$Password,
    [securestring]$NewPassword,
    [object]$Stream         # for tests: an object with Write(), ReadExisting() and Close()
)

# sends a line and returns the answer, without the echo and the prompt
function Send-Line([string]$line, [int]$seconds = 30) {
    $io.Write("$line`r")
    $text = ''
    $clock = [System.Diagnostics.Stopwatch]::StartNew()
    while ($text -notmatch '\n(> |password: |new password: |again: )$') {
        if ($clock.Elapsed.TotalSeconds -gt $seconds) {
            throw "the switch does not answer (command: $(($line -split ' ')[0]))"
        }
        $part = $io.ReadExisting()
        if ($part) { $text += $part } else { Start-Sleep -Milliseconds 10 }
    }
    $lines = $text -split "`r`n"
    $script:prompt = $lines[-1]
    if ($lines.Count -gt 2) { $lines[1..($lines.Count - 2)] }
}

function Read-Secret([securestring]$given, [string]$question) {
    if (-not $given) { $given = Read-Host $question -AsSecureString }
    [System.Net.NetworkCredential]::new('', $given).Password
}

# signs in and, if the password is still the initial one, has it changed
function Connect-Switch {
    if ($script:prompt -eq 'password: ') {
        $reply = @(Send-Line (Read-Secret $Password 'Switch password'))
        if ($script:prompt -eq 'password: ') { throw "password refused. $reply" }
    }
    if ($script:prompt -eq 'again: ') { $null = Send-Line '' }
    while ($script:prompt -eq 'new password: ') {
        Write-Host 'First sign-in: choose the new password (6-23 characters, no spaces). The web page uses it too.'
        $one = Read-Secret $NewPassword 'New password'
        $two = Read-Secret $NewPassword 'Repeat it'
        if (-not $one) { throw 'no password typed' }
        $null = Send-Line $one
        $reply = @(Send-Line $two) | Where-Object { $_ -like 'error:*' }
        if ($reply) {
            Write-Host $reply
            if ($NewPassword) { throw 'the new password is not acceptable' }
        }
    }
}

if ($Stream) {
    $io = $Stream
} else {
    $io = [System.IO.Ports.SerialPort]::new($Port, 115200, 'None', 8, 'One')
    try { $io.Open() } catch {
        Write-Host "Cannot open $Port (close other terminals): $($_.Exception.Message)"
        exit 1
    }
}

try {
    # clears a half-typed command, if any, and waits for the prompt
    $null = $io.ReadExisting()
    $null = Send-Line ("`b" * 96) 5
    Connect-Switch

    if ($Command) {
        Send-Line $Command
    } else {
        Write-Host "Type the commands ('help' for the list, 'exit' to leave)."
        while ($true) {
            $line = Read-Host 'gps208'
            if ($line -eq 'exit') { break }
            Send-Line $line | ForEach-Object { Write-Host $_ }
            if ($script:prompt -ne '> ') {
                if ($line -in 'logout', 'reboot') { break }
                Connect-Switch
            }
        }
    }
} catch {
    Write-Host "Error: $($_.Exception.Message)"
    exit 1
} finally {
    # does not leave the console signed in for whoever comes next
    if ($script:prompt -eq '> ') { try { $null = Send-Line 'logout' 5 } catch { } }
    $io.Close()
}
