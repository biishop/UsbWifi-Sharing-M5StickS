# Aide facultative cote PC : l'Explorateur de Windows ne rafraichit pas tout seul
# la fenetre d'un appareil MTP quand son contenu change (limite de Windows, aucun
# evenement MTP n'y change rien). Ce script surveille les fenetres ouvertes sur un
# Stick et fait l'equivalent de F5 quand le contenu a change.
# Usage : .\tools\explorer_autorefresh.ps1        (Ctrl+C pour arreter)
param([int] $PeriodMs = 700)
$shell = New-Object -ComObject Shell.Application

# Dossier relu depuis "Ce PC" : l'objet de la fenetre est aussi fige que son affichage.
function Get-FreshFolder([string] $Path) {
    $folder = $shell.Namespace(17)
    for ($depth = 0; $depth -lt 6; $depth++) {
        $next = $null
        foreach ($item in $folder.Items()) {
            if ($item.Path -eq $Path) { return $item.GetFolder }
            if ($Path.StartsWith($item.Path + '\')) { $next = $item; break }
        }
        if (-not $next) { return $null }
        $folder = $next.GetFolder
    }
    return $null
}

$seen = @{}
'Surveillance des fenetres de l''Explorateur ouvertes sur un Stick. Ctrl+C pour arreter.'
while ($true) {
    $alive = @{}
    foreach ($w in @($shell.Windows())) {
        try {
            $path = $w.Document.Folder.Self.Path
            if ($path -notmatch 'usb#vid_cafe&pid_4d01') { continue }
            $folder = Get-FreshFolder $path
            if (-not $folder) { continue }
            $sig = (@($folder.Items()) | ForEach-Object { "$($_.Name)|$($folder.GetDetailsOf($_, 2))|$($folder.GetDetailsOf($_, 3))" }) -join "`n"
            $key = "$($w.HWND)|$path"
            $alive[$key] = $true
            if ($seen.ContainsKey($key) -and $seen[$key] -ne $sig) {
                $w.Refresh()
                "$(Get-Date -Format HH:mm:ss) rafraichi : $($w.LocationName)"
            }
            $seen[$key] = $sig
        } catch { }
    }
    foreach ($k in @($seen.Keys)) { if (-not $alive.ContainsKey($k)) { $seen.Remove($k) } }
    Start-Sleep -Milliseconds $PeriodMs
}
