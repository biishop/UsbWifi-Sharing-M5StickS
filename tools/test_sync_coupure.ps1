# Test de l'etape c, cas difficiles (le Stick B doit avoir l'UART de commande) :
#   1. B hors ligne pendant qu'on ajoute, supprime et renomme sur A, puis retour de B
#      -> resynchronisation par comparaison des manifestes.
#   2. B redemarre en pleine reception d'un gros fichier -> pas de fichier partiel,
#      puis le fichier arrive complet.
# Usage : .\tools\test_sync_coupure.ps1 [-UartPort COM9] [-PortB COM12] [-Work dossier]
param(
    [string] $UartPort = 'COM9',
    [string] $PortB = 'COM12',
    [string] $Work = (Join-Path $env:TEMP 'mtp_sync_test_c2')
)
. (Join-Path $PSScriptRoot 'mtp.ps1')
$py = 'J:\Espressif\python_env\idf5.5_py3.14_env\Scripts\python.exe'
$back = Join-Path $Work 'back'
if (Test-Path $back) { Remove-Item $back -Recurse -Force }
New-Item -ItemType Directory -Force $Work, $back | Out-Null
$fail = 0
function Check([string] $Test, [bool] $Ok, [string] $Detail = '') {
    if (-not $Ok) { $script:fail++ }
    '{0,-52} {1}  {2}' -f $Test, $(if ($Ok) { 'OK   ' } else { 'ECHEC' }), $Detail
}
function Wait-Stick([string] $Name, [int] $TimeoutSec = 60) {
    $sw = [Diagnostics.Stopwatch]::StartNew()
    while ($sw.Elapsed.TotalSeconds -lt $TimeoutSec) {
        if (Get-StickStorage $Name) { return $true }
        Start-Sleep -Milliseconds 500
    }
    return $false
}

$a = Get-StickStorage 'Stick A'
if (-not $a -or -not (Get-StickStorage 'Stick B')) { throw 'Il faut les deux Sticks dans l''Explorateur' }

# Etat de depart commun aux deux Sticks.
$keep = Join-Path $Work 'garde.bin';    New-TestFile $keep 50000 70
$del  = Join-Path $Work 'asupprimer.bin'; New-TestFile $del 300000 71
$ren  = Join-Path $Work 'arenommer.bin';  New-TestFile $ren 80000 72
foreach ($f in $keep, $del, $ren) { $null = Copy-ToStick $a $f }
$ready = (Wait-Remote 'Stick B' 'garde.bin') -ne $null -and (Wait-Remote 'Stick B' 'asupprimer.bin') -ne $null -and (Wait-Remote 'Stick B' 'arenommer.bin') -ne $null
Check 'etat de depart present sur B' $ready

# --- 1. B hors ligne (mode download = firmware arrete) ---
& $py (Join-Path $PSScriptRoot 'uart_cmd.py') $UartPort D 2 | Out-Null
Start-Sleep 5
Check 'B hors ligne' (-not (Get-StickStorage 'Stick B'))
$a = Get-StickStorage 'Stick A'
$new = Join-Path $Work 'horsligne.bin'; New-TestFile $new 200000 73
$null = Copy-ToStick $a $new
$moved = Join-Path $back 'asupprimer.bin'
$script:Shell.Namespace($back).MoveHere((Find-StickItem $a 'asupprimer.bin'), 0x614)
$null = Wait-Remote 'Stick A' 'asupprimer.bin' $false 60
(Find-StickItem $a 'arenommer.bin').Name = 'renomme_horsligne.bin'
$null = Wait-Remote 'Stick A' 'renomme_horsligne.bin'
'modifications faites sur A pendant l''absence de B : ajout, suppression, renommage'

# Retour de B : le reset par watchdog relance le firmware.
& $py -m esptool --chip esp32s3 -p $PortB --before no_reset --after watchdog_reset chip_id 2>&1 | Out-Null
$sw = [Diagnostics.Stopwatch]::StartNew()
Check 'B de retour dans l''Explorateur' (Wait-Stick 'Stick B')
$t = Wait-Remote 'Stick B' 'horsligne.bin'
Check 'ajout rattrape par B' ($null -ne $t -and (Test-RemoteContent 'Stick B' 'horsligne.bin' $new $back)) "$([math]::Round($sw.Elapsed.TotalSeconds,1)) s apres le reset"
Check 'suppression rattrapee par B' ($null -ne (Wait-Remote 'Stick B' 'asupprimer.bin' $false 30))
Check 'renommage rattrape par B' ($null -ne (Wait-Remote 'Stick B' 'renomme_horsligne.bin' $true 30) -and $null -ne (Wait-Remote 'Stick B' 'arenommer.bin' $false 30))
Check 'fichier non touche toujours identique sur B' (Test-RemoteContent 'Stick B' 'garde.bin' $keep $back)

# --- 2. B redemarre pendant qu'il recoit un gros fichier ---
$big = Join-Path $Work 'coupe2M.bin'; New-TestFile $big 2097152 74
$a = Get-StickStorage 'Stick A'
$null = Copy-ToStick $a $big
Start-Sleep -Milliseconds 1500            # B est en train de recevoir (plusieurs secondes pour 2 Mo)
$early = [bool](Get-Remote 'Stick B' 'coupe2M.bin')
& $py (Join-Path $PSScriptRoot 'uart_cmd.py') $UartPort R 1 | Out-Null
Check 'coupure tombee pendant la reception' (-not $early) $(if ($early) { 'le fichier etait deja arrive : test non concluant' })
Start-Sleep 3
Check 'B de retour apres la coupure' (Wait-Stick 'Stick B')
$partial = Get-Remote 'Stick B' 'coupe2M.bin'
$partialNote = if ($partial) { "deja present, taille $((Get-StickStorage 'Stick B').GetDetailsOf($partial, 2))" } else { 'absent juste apres le redemarrage' }
$t = Wait-Remote 'Stick B' 'coupe2M.bin' $true 120
Check 'gros fichier complet sur B apres la coupure' ($null -ne $t -and (Test-RemoteContent 'Stick B' 'coupe2M.bin' $big $back)) $partialNote

Start-Sleep 2
$la = Get-StickItems (Get-StickStorage 'Stick A') | Sort-Object Name | ForEach-Object { "$($_.Name) [$($_.Size)]" }
$lb = Get-StickItems (Get-StickStorage 'Stick B') | Sort-Object Name | ForEach-Object { "$($_.Name) [$($_.Size)]" }
"Stick A : $($la -join ', ')"
"Stick B : $($lb -join ', ')"
Check 'les deux Sticks listent la meme chose' (($la -join '|') -eq ($lb -join '|'))
"Echecs : $fail"
