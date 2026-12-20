# Makes a test instance of BBCF: a folder that runs like the real install but keeps its own
# settings, save, mod files and logs, so two (or more) copies of the game can run side by side
# on one PC (TestLink, docs/TestLink.md). Costs almost no disk:
#   - data\*            junctions to the real install's folders, except data\Sound\BGM:
#   - data\Sound\BGM    a real folder of HARD LINKS to the real files (the mod writes its music
#                       caches there - replacements, received songs - so each instance needs
#                       its own folder; it replaces files by writing a new one and moving it, which
#                       swaps the link, never the shared content)
#   - BBCF.exe, steam_api.dll  hard links; steam_appid.txt so it starts outside Steam's launcher
#   - settings.ini, palettes.ini, menus.ini, Save\, slots\, BBCF_IM\ small files: copies
#
# Usage (from PowerShell or WSL via powershell.exe):
#   make_instance.ps1 -Name A -Dll <path to dinput8.dll> [-Source <real install>] [-Root D:\BBCF_Test]
# Run it again to refresh the DLL and settings (the data links are kept).
param(
    [Parameter(Mandatory = $true)][string]$Name,
    [Parameter(Mandatory = $true)][string]$Dll,
    [string]$Source = 'D:\SteamLibrary\steamapps\common\BlazBlue Centralfiction',
    [string]$Root = 'D:\BBCF_Test'
)
$ErrorActionPreference = 'Stop'
$dst = Join-Path $Root $Name
New-Item -ItemType Directory -Force -Path $dst | Out-Null

# Music files: the big .pac files are links (the mod replaces those by writing a new file and
# moving it, which swaps the link). Everything else there - .pac.gain volume stamps,
# .converter_version - is rewritten IN PLACE, and through a link that rewrote the real install's
# file (2026-12-20). Those are copies.
function Link-Music($from, $to) {
    if ($from -like '*.pac') { Link-File $from $to }
    else { Copy-Item -Force $from $to }
}

function Link-File($from, $to) {
    if (Test-Path $to) { Remove-Item -Force $to }
    New-Item -ItemType HardLink -Path $to -Target $from | Out-Null
}

# The exe and Steam's DLL: links. The mod's DLL: a copy (rebuilt between runs).
Link-File (Join-Path $Source 'BBCF.exe') (Join-Path $dst 'BBCF.exe')
Link-File (Join-Path $Source 'steam_api.dll') (Join-Path $dst 'steam_api.dll')
Set-Content -NoNewline -Path (Join-Path $dst 'steam_appid.txt') -Value '586140'
Copy-Item -Force $Dll (Join-Path $dst 'dinput8.dll')

# Settings and saves: copies (each instance changes its own).
foreach ($f in 'settings.ini', 'palettes.ini', 'menus.ini') {
    $p = Join-Path $Source $f
    if (Test-Path $p) { Copy-Item -Force $p (Join-Path $dst $f) }
}
foreach ($d in 'Save', 'slots') {
    $p = Join-Path $Source $d
    if ((Test-Path $p) -and -not (Test-Path (Join-Path $dst $d))) { Copy-Item -Recurse $p (Join-Path $dst $d) }
}
# The mod's folder: its small files (inis, lists, pictures), not logs, dumps, bots or packs.
$im = Join-Path $dst 'BBCF_IM'
New-Item -ItemType Directory -Force -Path $im | Out-Null
Get-ChildItem -File (Join-Path $Source 'BBCF_IM') | Where-Object {
    $_.Length -lt 2MB -and $_.Extension -in '.ini', '.txt', '.json', '.cfg' -and $_.Name -notlike 'DEBUG*'
} | ForEach-Object { Copy-Item -Force $_.FullName (Join-Path $im $_.Name) }
foreach ($d in 'JukeboxArt') {
    $p = Join-Path (Join-Path $Source 'BBCF_IM') $d
    if (Test-Path $p) { Copy-Item -Recurse -Force $p $im }
}
Remove-Item -Force -ErrorAction SilentlyContinue (Join-Path $im 'testlink.ini')

# data: junctions, except data\Sound, whose BGM folder is the instance's own.
$data = Join-Path $dst 'data'
if (-not (Test-Path $data)) {
    New-Item -ItemType Directory -Path $data | Out-Null
    Get-ChildItem -Directory (Join-Path $Source 'data') | Where-Object { $_.Name -ne 'Sound' } | ForEach-Object {
        New-Item -ItemType Junction -Path (Join-Path $data $_.Name) -Target $_.FullName | Out-Null
    }
    Get-ChildItem -File (Join-Path $Source 'data') | ForEach-Object { Link-File $_.FullName (Join-Path $data $_.Name) }
    $sound = Join-Path $data 'Sound'
    New-Item -ItemType Directory -Path $sound | Out-Null
    Get-ChildItem -Directory (Join-Path $Source 'data\Sound') | Where-Object { $_.Name -ne 'BGM' } | ForEach-Object {
        New-Item -ItemType Junction -Path (Join-Path $sound $_.Name) -Target $_.FullName | Out-Null
    }
    Get-ChildItem -File (Join-Path $Source 'data\Sound') | ForEach-Object { Link-File $_.FullName (Join-Path $sound $_.Name) }
    $bgm = Join-Path $sound 'BGM'
    New-Item -ItemType Directory -Path $bgm | Out-Null
    $srcBgm = Join-Path $Source 'data\Sound\BGM'
    Get-ChildItem -File $srcBgm | ForEach-Object { Link-Music $_.FullName (Join-Path $bgm $_.Name) }
    # The user's songs and the replacements as they are now; received songs start empty.
    foreach ($d in 'custom', 'BBCFIM_Music') {
        $from = Join-Path $srcBgm $d
        if (Test-Path $from) {
            $to = Join-Path $bgm $d
            New-Item -ItemType Directory -Path $to | Out-Null
            Get-ChildItem -File $from | ForEach-Object { Link-Music $_.FullName (Join-Path $to $_.Name) }
        }
    }
    New-Item -ItemType Directory -Path (Join-Path $bgm 'BBCFIM_Shared') | Out-Null
    # Any other folder under BGM (old/...): junction.
    Get-ChildItem -Directory $srcBgm | Where-Object { $_.Name -notin 'custom', 'BBCFIM_Music', 'BBCFIM_Shared' } | ForEach-Object {
        New-Item -ItemType Junction -Path (Join-Path $bgm $_.Name) -Target $_.FullName | Out-Null
    }
}
"instance $Name ready at $dst"
