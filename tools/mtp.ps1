# Pilotage d'un Stick MTP par l'Explorateur Windows (Shell.Application), pour les tests.
# A charger avec :  . .\tools\mtp.ps1
# Les chemins MTP ne sont pas accessibles par Copy-Item : tout passe par le shell.

$script:Shell = New-Object -ComObject Shell.Application

# Dossier shell du stockage d'un Stick ("Stick A" / "Stick B"), ou $null.
function Get-StickStorage([string] $Name) {
    $dev = $script:Shell.Namespace(17).Items() | Where-Object { $_.Name -eq $Name } | Select-Object -First 1
    if (-not $dev) { return $null }
    $store = $dev.GetFolder.Items() | Select-Object -First 1
    if (-not $store) { return $null }
    return $store.GetFolder
}

function Get-StickItems($Folder) {
    $Folder.Items() | ForEach-Object {
        [pscustomobject]@{ Name = $_.Name; Size = $Folder.GetDetailsOf($_, 2); Date = $Folder.GetDetailsOf($_, 3); IsFolder = $_.IsFolder }
    }
}

function Find-StickItem($Folder, [string] $Name) {
    $Folder.Items() | Where-Object { $_.Name -eq $Name } | Select-Object -First 1
}

# Copie un fichier local vers le Stick et attend qu'il y apparaisse. Renvoie la duree en secondes.
function Copy-ToStick($Folder, [string] $LocalPath, [int] $TimeoutSec = 120) {
    $name = Split-Path $LocalPath -Leaf
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $Folder.CopyHere($LocalPath, 0x614)   # sans interface, oui a tout
    while ($sw.Elapsed.TotalSeconds -lt $TimeoutSec) {
        if (Find-StickItem $Folder $name) { return [math]::Round($sw.Elapsed.TotalSeconds, 2) }
        Start-Sleep -Milliseconds 100
    }
    throw "Copie de $name vers le Stick : delai depasse"
}

# Copie un fichier du Stick vers un dossier local et attend la fin. Renvoie la duree en secondes.
function Copy-FromStick($Folder, [string] $Name, [string] $LocalDir, [long] $ExpectedSize, [int] $TimeoutSec = 120) {
    $item = Find-StickItem $Folder $Name
    if (-not $item) { throw "$Name absent du Stick" }
    $dest = Join-Path $LocalDir $Name
    if (Test-Path $dest) { Remove-Item $dest -Force }
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $script:Shell.Namespace($LocalDir).CopyHere($item, 0x614)
    while ($sw.Elapsed.TotalSeconds -lt $TimeoutSec) {
        if ((Test-Path $dest) -and ((Get-Item $dest).Length -eq $ExpectedSize)) {
            try { $s = [IO.File]::Open($dest, 'Open', 'Read', 'None'); $s.Close(); return [math]::Round($sw.Elapsed.TotalSeconds, 2) } catch { }
        }
        Start-Sleep -Milliseconds 100
    }
    throw "Copie de $Name depuis le Stick : delai depasse"
}

# Fichier local de taille donnee, contenu pseudo-aleatoire reproductible.
function New-TestFile([string] $Path, [int] $Size, [int] $Seed = 1) {
    $bytes = New-Object byte[] $Size
    (New-Object Random $Seed).NextBytes($bytes)
    [IO.File]::WriteAllBytes($Path, $bytes)
}

# Vide le Stick : deplace tout vers un dossier local jetable (pas de boite de confirmation).
function Clear-Stick($Folder, [string] $TrashDir, [int] $TimeoutSec = 120) {
    if (Test-Path $TrashDir) { Remove-Item $TrashDir -Recurse -Force }
    New-Item -ItemType Directory -Force $TrashDir | Out-Null
    $trash = $script:Shell.Namespace($TrashDir)
    foreach ($item in @($Folder.Items())) { $trash.MoveHere($item, 0x614) }
    $sw = [Diagnostics.Stopwatch]::StartNew()
    while (@($Folder.Items()).Count -gt 0) {
        if ($sw.Elapsed.TotalSeconds -gt $TimeoutSec) { throw 'Vidage du Stick : delai depasse' }
        Start-Sleep -Milliseconds 200
    }
}

# Element designe par "nom" ou "dossier/nom" sur un Stick (relu a chaque appel), ou $null.
function Get-Remote([string] $Stick, [string] $Rel) {
    $f = Get-StickStorage $Stick
    if (-not $f) { return $null }
    foreach ($part in $Rel.Split('/')) {
        $item = Find-StickItem $f $part
        if (-not $item) { return $null }
        if ($item.IsFolder) { $f = $item.GetFolder }
    }
    return $item
}

# Attend qu'un element apparaisse (ou disparaisse). Renvoie la duree en secondes, $null si delai depasse.
function Wait-Remote([string] $Stick, [string] $Rel, [bool] $Present = $true, [int] $TimeoutSec = 90) {
    $sw = [Diagnostics.Stopwatch]::StartNew()
    while ($sw.Elapsed.TotalSeconds -lt $TimeoutSec) {
        if ([bool](Get-Remote $Stick $Rel) -eq $Present) { return [math]::Round($sw.Elapsed.TotalSeconds, 1) }
        Start-Sleep -Milliseconds 200
    }
    return $null
}

# Relit un fichier depuis un Stick et compare son contenu a un fichier local.
function Test-RemoteContent([string] $Stick, [string] $Rel, [string] $Local, [string] $BackDir) {
    $parent = Get-StickStorage $Stick
    $parts = $Rel.Split('/')
    if ($parts.Count -gt 1) { $parent = (Find-StickItem $parent $parts[0]).GetFolder }
    $name = $parts[-1]
    $null = Copy-FromStick $parent $name $BackDir (Get-Item $Local).Length
    return (Get-FileHash $Local).Hash -eq (Get-FileHash (Join-Path $BackDir $name)).Hash
}
