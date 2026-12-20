# Test de l'etape c : ce qui est fait sur un Stick doit apparaitre sur l'autre.
# Les deux Sticks sont branches sur ce PC et vus comme "Stick A" et "Stick B".
# Usage : .\tools\test_sync.ps1 [-LogPort COM9] [-Work dossier]
param(
    [string] $LogPort,
    [string] $Work = (Join-Path $env:TEMP 'mtp_sync_test_c')
)
. (Join-Path $PSScriptRoot 'mtp.ps1')
$py = 'J:\Espressif\python_env\idf5.5_py3.14_env\Scripts\python.exe'
$back = Join-Path $Work 'back'
New-Item -ItemType Directory -Force $Work | Out-Null
if (Test-Path $back) { Remove-Item $back -Recurse -Force }
New-Item -ItemType Directory -Force $back | Out-Null

$job = $null
if ($LogPort) {
    $job = Start-Job -ArgumentList $py, (Join-Path $PSScriptRoot 'read_log.py'), $LogPort {
        param($py, $script, $port) & $py $script $port 900 2>&1
    }
}

$fail = 0
$report = @()
function Add-Result([string] $Test, [bool] $Ok, [string] $Detail = '') {
    if (-not $Ok) { $script:fail++ }
    $script:report += [pscustomobject]@{ Test = $Test; Resultat = $(if ($Ok) { 'OK' } else { 'ECHEC' }); Detail = $Detail }
}

$a = Get-StickStorage 'Stick A'
$b = Get-StickStorage 'Stick B'
if (-not $a -or -not $b) { throw 'Il faut les deux Sticks (Stick A et Stick B) dans l''Explorateur' }

# 1. Vider A : B doit se vider tout seul.
$namesB = @($b.Items() | ForEach-Object { $_.Name })
Clear-Stick $a (Join-Path $Work 'corbeille')
$sw = [Diagnostics.Stopwatch]::StartNew()
while (@((Get-StickStorage 'Stick B').Items()).Count -gt 0 -and $sw.Elapsed.TotalSeconds -lt 60) { Start-Sleep -Milliseconds 300 }
$left = @((Get-StickStorage 'Stick B').Items()).Count
Add-Result 'vidage de A propage a B' ($left -eq 0) "$($namesB.Count) element(s) au depart, $left restant(s) apres $([math]::Round($sw.Elapsed.TotalSeconds,1)) s"

# 2. Fichiers de A vers B, avec verification du contenu relu sur B.
$sizes = [ordered]@{ 's52.bin' = 52; 's100k.bin' = 100000; 's1M.bin' = 1048576; 's2M.bin' = 2097152 }
$seed = 40
foreach ($name in $sizes.Keys) {
    $src = Join-Path $Work $name
    New-TestFile $src $sizes[$name] ($seed++)
    try {
        $tCopy = Copy-ToStick $a $src
        $tSync = Wait-Remote 'Stick B' $name
        $ok = $null -ne $tSync -and (Test-RemoteContent 'Stick B' $name $src $back)
        Add-Result "A -> B $name" $ok "copie sur A $tCopy s, visible sur B $tSync s plus tard"
    } catch { Add-Result "A -> B $name" $false $_.Exception.Message }
}

# 3. De B vers A.
try {
    $src = Join-Path $Work 'retour300k.bin'
    New-TestFile $src 300000 50
    $tCopy = Copy-ToStick $b $src
    $tSync = Wait-Remote 'Stick A' 'retour300k.bin'
    Add-Result 'B -> A retour300k.bin' ($null -ne $tSync -and (Test-RemoteContent 'Stick A' 'retour300k.bin' $src $back)) "copie sur B $tCopy s, visible sur A $tSync s plus tard"
} catch { Add-Result 'B -> A retour300k.bin' $false $_.Exception.Message }

# 4. Remplacement d'un fichier existant par un autre contenu (meme nom, meme taille).
try {
    $src = Join-Path $Work 's100k.bin'
    New-TestFile $src 100000 99
    $a.CopyHere($src, 0x614)
    $ok = $false
    $sw = [Diagnostics.Stopwatch]::StartNew()
    while (-not $ok -and $sw.Elapsed.TotalSeconds -lt 40) {
        Start-Sleep 3
        try { $ok = Test-RemoteContent 'Stick B' 's100k.bin' $src $back } catch { }
    }
    Add-Result 'remplacement sur A -> B' $ok "nouveau contenu lu sur B apres $([math]::Round($sw.Elapsed.TotalSeconds,1)) s"
} catch { Add-Result 'remplacement sur A -> B' $false $_.Exception.Message }

# 5. Renommage sur B.
try {
    (Find-StickItem $b 's52.bin').Name = 'renomme.bin'
    $t = Wait-Remote 'Stick A' 'renomme.bin'
    $gone = Wait-Remote 'Stick A' 's52.bin' $false 20
    Add-Result 'renommage sur B -> A' ($null -ne $t -and $null -ne $gone) "nouveau nom visible apres $t s"
} catch { Add-Result 'renommage sur B -> A' $false $_.Exception.Message }

# 6. Dossier et fichier dans le dossier, depuis A.
try {
    $a.NewFolder('Dossier')
    $t = Wait-Remote 'Stick B' 'Dossier'
    Add-Result 'dossier cree sur A -> B' ($null -ne $t) "visible apres $t s"
    $src = Join-Path $Work 'dedans.bin'
    New-TestFile $src 20000 60
    $null = Copy-ToStick (Find-StickItem $a 'Dossier').GetFolder $src
    $t = Wait-Remote 'Stick B' 'Dossier/dedans.bin'
    Add-Result 'fichier dans le dossier A -> B' ($null -ne $t -and (Test-RemoteContent 'Stick B' 'Dossier/dedans.bin' $src $back)) "visible apres $t s"
} catch { Add-Result 'dossier' $false $_.Exception.Message }

# 7. Suppression sur B (un deplacement vers le PC supprime sans boite de confirmation).
try {
    $moved = Join-Path $back 's1M.bin'
    if (Test-Path $moved) { Remove-Item $moved -Force }
    $script:Shell.Namespace($back).MoveHere((Find-StickItem $b 's1M.bin'), 0x614)
    $null = Wait-Remote 'Stick B' 's1M.bin' $false 60
    $t = Wait-Remote 'Stick A' 's1M.bin' $false 60
    Add-Result 'suppression sur B -> A' ($null -ne $t) "disparu de A apres $t s"
} catch { Add-Result 'suppression sur B -> A' $false $_.Exception.Message }

$report | Format-Table -AutoSize -Wrap | Out-String -Width 200

# Etat final : les deux Sticks doivent lister la meme chose.
Start-Sleep 2
$la = Get-StickItems (Get-StickStorage 'Stick A') | Sort-Object Name | ForEach-Object { "$($_.Name) [$($_.Size)]" }
$lb = Get-StickItems (Get-StickStorage 'Stick B') | Sort-Object Name | ForEach-Object { "$($_.Name) [$($_.Size)]" }
"Stick A : $($la -join ', ')"
"Stick B : $($lb -join ', ')"
if (($la -join '|') -ne ($lb -join '|')) { $fail++; 'ECHEC : les deux Sticks ne listent pas la meme chose' }

if ($job) {
    Start-Sleep 1
    Stop-Job $job
    $log = Join-Path $Work 'stickB.log'
    Receive-Job $job | Out-File -Encoding utf8 $log
    Remove-Job $job -Force
    "Logs du Stick B : $log"
}
"Echecs : $fail"
