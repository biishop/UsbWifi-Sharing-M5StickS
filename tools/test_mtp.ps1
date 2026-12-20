# Test de l'etape b sur un Stick : copie aller-retour avec verification du contenu,
# tailles limites, dossier, renommage, suppression. Mesure les debits.
# Usage : .\tools\test_mtp.ps1 -Stick 'Stick B' [-LogPort COM9]
param(
    [string] $Stick = 'Stick B',
    [string] $LogPort,
    [string] $Work = (Join-Path $env:TEMP 'mtp_sync_test')
)
. (Join-Path $PSScriptRoot 'mtp.ps1')
$py = 'J:\Espressif\python_env\idf5.5_py3.14_env\Scripts\python.exe'
$back = Join-Path $Work 'back'
New-Item -ItemType Directory -Force $Work, $back | Out-Null

$job = $null
if ($LogPort) {
    $job = Start-Job -ArgumentList $py, (Join-Path $PSScriptRoot 'read_log.py'), $LogPort {
        param($py, $script, $port) & $py $script $port 600 2>&1
    }
}

$f = Get-StickStorage $Stick
if (-not $f) { throw "$Stick introuvable dans l'Explorateur" }
Clear-Stick $f (Join-Path $Work 'corbeille')
if (Test-Path $back) { Remove-Item $back -Recurse -Force }
New-Item -ItemType Directory -Force $back | Out-Null
$results = @()
$fail = 0

# Tailles choisies pour les cas limites du transport (multiples de 64 et de 4096 avec l'en-tete de 12 octets).
$sizes = [ordered]@{ 'vide.bin' = 0; 't52.bin' = 52; 't4084.bin' = 4084; 't8180.bin' = 8180; 't100k.bin' = 100000; 't1M.bin' = 1048576; 't2M.bin' = 2097152 }
$seed = 10
foreach ($name in $sizes.Keys) {
    $size = $sizes[$name]
    $src = Join-Path $Work $name
    New-TestFile $src $size ($seed++)
    $row = [ordered]@{ Fichier = $name; Octets = $size; Ecriture_s = $null; Lecture_s = $null; Ecr_ko_s = $null; Lec_ko_s = $null; Contenu = '' }
    try {
        $row.Ecriture_s = Copy-ToStick $f $src
        $row.Lecture_s = Copy-FromStick $f $name $back $size
        if ($size -ge 100000) {
            $row.Ecr_ko_s = [math]::Round($size / 1024 / $row.Ecriture_s)
            $row.Lec_ko_s = [math]::Round($size / 1024 / $row.Lecture_s)
        }
        $same = (Get-FileHash $src).Hash -eq (Get-FileHash (Join-Path $back $name)).Hash
        $row.Contenu = if ($same) { 'identique' } else { 'DIFFERENT' }
        if (-not $same) { $fail++ }
    } catch {
        $row.Contenu = "ERREUR : $($_.Exception.Message)"
        $fail++
    }
    $results += [pscustomobject]$row
}
$results | Format-Table -AutoSize | Out-String -Width 200

# Dossier, fichier dans un dossier, renommage, suppression
$checks = [ordered]@{}
try {
    $f.NewFolder('Dossier')
    Start-Sleep 1
    $dir = Find-StickItem $f 'Dossier'
    $checks['creation de dossier'] = [bool]$dir
    if ($dir) {
        $null = Copy-ToStick $dir.GetFolder (Join-Path $Work 't100k.bin')
        $checks['fichier dans le dossier'] = [bool](Find-StickItem $dir.GetFolder 't100k.bin')
    }
    $item = Find-StickItem $f 't52.bin'
    $item.Name = 'renomme.bin'
    Start-Sleep 1
    $checks['renommage'] = [bool](Find-StickItem $f 'renomme.bin') -and -not (Find-StickItem $f 't52.bin')
    # Suppression : un deplacement vers le PC supprime l'original sans boite de confirmation.
    $moved = Join-Path $back 'vide.bin'
    if (Test-Path $moved) { Remove-Item $moved -Force }
    $script:Shell.Namespace($back).MoveHere((Find-StickItem $f 'vide.bin'), 0x614)
    Start-Sleep 2
    $checks['suppression'] = -not (Find-StickItem $f 'vide.bin')
} catch {
    $checks["ERREUR : $($_.Exception.Message)"] = $false
}
$checks.GetEnumerator() | ForEach-Object { if (-not $_.Value) { $fail++ }; '{0,-28} {1}' -f $_.Key, $(if ($_.Value) { 'OK' } else { 'ECHEC' }) }

''
'Contenu final du Stick :'
Get-StickItems (Get-StickStorage $Stick) | Format-Table -AutoSize | Out-String -Width 200

if ($job) {
    Start-Sleep 1
    Stop-Job $job
    $log = Join-Path $Work 'stick.log'
    Receive-Job $job | Out-File -Encoding utf8 $log
    Remove-Job $job -Force
    "Logs du Stick : $log"
}
"Echecs : $fail"
