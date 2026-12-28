# Configurazione dello switch dalla seriale a 4 fori (115200 8N1), col firmware 0.3.0 o successivo.
# Uso:  .\gps208-seriale.ps1                          terminale: scrivi i comandi, "esci" per uscire
#       .\gps208-seriale.ps1 -Comando "vlan"          un solo comando
#       .\gps208-seriale.ps1 -Salva switch.txt        copia la configurazione in un file
#       .\gps208-seriale.ps1 -Carica switch.txt       la rimanda allo switch
# La password e' la stessa della pagina web. Al primo accesso (admin) va cambiata.
# La password e l'adozione UniFi non finiscono nel file.
param(
    [string]$Port = 'COM4',
    [string]$Comando,
    [string]$Salva,
    [string]$Carica,
    [securestring]$Password,
    [securestring]$NuovaPassword,
    [object]$Stream         # per le prove: un oggetto con Write(), ReadExisting() e Close()
)

# manda una riga e restituisce la risposta, senza l'eco e senza il prompt
function Send-Line([string]$line, [int]$seconds = 30) {
    $io.Write("$line`r")
    $text = ''
    $clock = [System.Diagnostics.Stopwatch]::StartNew()
    while ($text -notmatch '\n(> |password: |new password: |again: )$') {
        if ($clock.Elapsed.TotalSeconds -gt $seconds) {
            throw "lo switch non risponde (comando: $(($line -split ' ')[0]))"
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

# entra, e se la password e' ancora quella iniziale la fa cambiare
function Connect-Switch {
    if ($script:prompt -eq 'password: ') {
        $reply = @(Send-Line (Read-Secret $Password 'Password dello switch'))
        if ($script:prompt -eq 'password: ') { throw "password rifiutata. $reply" }
    }
    if ($script:prompt -eq 'again: ') { $null = Send-Line '' }
    while ($script:prompt -eq 'new password: ') {
        Write-Host 'Primo accesso: scegli la nuova password (6-23 caratteri, senza spazi). Vale anche per la pagina web.'
        $one = Read-Secret $NuovaPassword 'Nuova password'
        $two = Read-Secret $NuovaPassword 'Ripetila'
        if (-not $one) { throw 'nessuna password scritta' }
        $null = Send-Line $one
        $reply = @(Send-Line $two) | Where-Object { $_ -like 'error:*' }
        if ($reply) {
            Write-Host $reply
            if ($NuovaPassword) { throw 'la nuova password non va bene' }
        }
    }
}

if ($Stream) {
    $io = $Stream
} else {
    $io = [System.IO.Ports.SerialPort]::new($Port, 115200, 'None', 8, 'One')
    try { $io.Open() } catch {
        Write-Host "Non riesco ad aprire $Port (chiudi altri terminali): $($_.Exception.Message)"
        exit 1
    }
}

try {
    # cancella un eventuale comando lasciato a meta' e aspetta il prompt
    $null = $io.ReadExisting()
    $null = Send-Line ("`b" * 96) 5
    Connect-Switch

    if ($Salva) {
        $config = @(Send-Line 'show config')
        if (-not $config -or $config[0] -notlike '# GPS208*') { throw 'risposta inattesa: niente salvato' }
        Set-Content -Path $Salva -Value $config -Encoding ascii
        Write-Host "Configurazione salvata in $Salva ($($config.Count) righe)"
    } elseif ($Carica) {
        $errors = 0
        foreach ($raw in Get-Content -Path $Carica -ErrorAction Stop) {
            $line = $raw.Trim()
            if (-not $line -or $line.StartsWith('#')) { continue }
            if ($line -eq 'save' -and $errors) {
                Write-Host "Non salvo: ci sono $errors righe rifiutate. Con 'reboot' torni alla configurazione salvata."
                continue
            }
            $bad = @(Send-Line $line) | Where-Object { $_ -like 'error:*' }
            if ($bad) {
                Write-Host "$line  ->  $bad"
                $errors++
            }
        }
        if ($errors) { exit 1 }
        Write-Host 'Configurazione caricata.'
    } elseif ($Comando) {
        Send-Line $Comando
    } else {
        Write-Host "Scrivi i comandi ('help' per l'elenco, 'esci' per uscire)."
        while ($true) {
            $line = Read-Host 'gps208'
            if ($line -in 'esci', 'exit') { break }
            Send-Line $line | ForEach-Object { Write-Host $_ }
            if ($script:prompt -ne '> ') {
                if ($line -in 'logout', 'reboot') { break }
                Connect-Switch
            }
        }
    }
} catch {
    Write-Host "Errore: $($_.Exception.Message)"
    exit 1
} finally {
    # non lascia la seriale aperta a chi arriva dopo
    if ($script:prompt -eq '> ') { try { $null = Send-Line 'logout' 5 } catch { } }
    $io.Close()
}
