# Lance idf.py dans l'environnement ESP-IDF installe sur J:.
# Exemple : .\tools\idf.ps1 build        .\tools\idf.ps1 -p COM11 flash
$env:IDF_TOOLS_PATH = 'J:\Espressif'
. J:\esp\esp-idf\export.ps1 *> $null
Set-Location (Split-Path $PSScriptRoot -Parent)
idf.py @args
exit $LASTEXITCODE
