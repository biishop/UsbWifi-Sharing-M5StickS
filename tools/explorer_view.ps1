# Observe ce qu'une fenetre de l'Explorateur AFFICHE vraiment (UI Automation),
# pour verifier le rafraichissement automatique sans F5.
# A charger avec :  . .\tools\explorer_view.ps1   (apres mtp.ps1)
Add-Type -AssemblyName UIAutomationClient, UIAutomationTypes

# Ouvre une fenetre de l'Explorateur sur le stockage d'un Stick. Renvoie son handle.
function Open-StickWindow([string] $Stick, [int] $TimeoutSec = 20) {
    $store = Get-StickStorage $Stick
    if (-not $store) { throw "$Stick introuvable" }
    $path = $store.Self.Path
    $before = @($script:Shell.Windows() | ForEach-Object { $_.HWND })
    $store.Self.InvokeVerb('open')      # Shell.Open ne sait pas ouvrir un chemin MTP
    $sw = [Diagnostics.Stopwatch]::StartNew()
    while ($sw.Elapsed.TotalSeconds -lt $TimeoutSec) {
        $w = $script:Shell.Windows() | Where-Object { $before -notcontains $_.HWND -and $_.Document.Folder.Self.Path -eq $path } | Select-Object -First 1
        if ($w) { Start-Sleep 2; return [int]$w.HWND }
        Start-Sleep -Milliseconds 300
    }
    throw "La fenetre de $Stick ne s'est pas ouverte"
}

# Noms des elements affiches dans la fenetre (pas ceux du peripherique).
function Get-WindowItems([int] $Hwnd) {
    $el = [Windows.Automation.AutomationElement]::FromHandle([IntPtr]$Hwnd)
    $cond = New-Object Windows.Automation.PropertyCondition([Windows.Automation.AutomationElement]::ControlTypeProperty, [Windows.Automation.ControlType]::ListItem)
    $names = @()
    # Seules les lignes visibles a l'ecran sont vues : tester avec peu de fichiers.
    try {
        foreach ($item in $el.FindAll([Windows.Automation.TreeScope]::Descendants, $cond)) {
            if ($item.Current.ClassName -eq 'UIItem') { $names += $item.Current.Name }
        }
    } catch { return @('<fenetre en cours de rafraichissement>') }
    return $names
}

# Attend qu'un nom apparaisse (ou disparaisse) a l'ecran. Renvoie la duree, $null si delai depasse.
function Wait-WindowItem([int] $Hwnd, [string] $Name, [bool] $Present = $true, [int] $TimeoutSec = 30) {
    $sw = [Diagnostics.Stopwatch]::StartNew()
    while ($sw.Elapsed.TotalSeconds -lt $TimeoutSec) {
        if ((@(Get-WindowItems $Hwnd) -contains $Name) -eq $Present) { return [math]::Round($sw.Elapsed.TotalSeconds, 1) }
        Start-Sleep -Milliseconds 300
    }
    return $null
}

function Close-StickWindow([int] $Hwnd) {
    $script:Shell.Windows() | Where-Object { $_.HWND -eq $Hwnd } | ForEach-Object { $_.Quit() }
}
