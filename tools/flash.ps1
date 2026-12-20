# Flashe un Stick deja en mode download (ecran noir), puis le relance.
# Usage : .\tools\flash.ps1 COM12 [-LogPort COM9] [-LogSeconds 20]
# Avec -LogPort, capture les logs UART depuis le redemarrage.
param(
    [Parameter(Mandatory)] [string] $Port,
    [string] $LogPort,
    [int] $LogSeconds = 20
)
$py = 'J:\Espressif\python_env\idf5.5_py3.14_env\Scripts\python.exe'
$root = Split-Path $PSScriptRoot -Parent
Push-Location (Join-Path $root 'build')
& $py -m esptool --chip esp32s3 -p $Port -b 460800 --before no_reset --after no_reset write_flash '@flash_args' 2>&1 |
    Select-String -Pattern 'Hash of data|rror|fail|Staying'
Pop-Location
$job = $null
if ($LogPort) {
    $job = Start-Job -ArgumentList $py, (Join-Path $root 'tools\read_log.py'), $LogPort, $LogSeconds {
        param($py, $script, $port, $secs) & $py $script $port $secs 2>&1
    }
    Start-Sleep -Milliseconds 1500
}
# Le reset par watchdog est le seul qui fait sortir l'ESP32-S3 du mode download.
& $py -m esptool --chip esp32s3 -p $Port --before no_reset --after watchdog_reset chip_id 2>&1 |
    Select-String -Pattern 'watchdog|rror|fail'
if ($job) {
    Wait-Job $job -Timeout ($LogSeconds + 30) | Out-Null
    Receive-Job $job
    Remove-Job $job -Force
}
