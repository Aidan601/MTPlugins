# Writes the disk space each component needs as Inno defines, run by MTPlugins.iss while it compiles.
# Usage: sizes.ps1 <repo root> <output .isi>
param([string]$Root, [string]$Out)
$ErrorActionPreference = 'Stop'
$plugins = Join-Path $Root 'build\Release\plugins'
function Tree([string]$Dir) {
    $path = Join-Path $Root $Dir
    if (-not (Test-Path -LiteralPath $path)) { return 0 }
    [long](Get-ChildItem -LiteralPath $path -Recurse -File | Measure-Object Length -Sum).Sum
}
# The build folder holds symbols too, Setup installs only the programs
function Programs([string]$Dir) { [long](Get-ChildItem -Path "$Dir\*" -Include *.dll, *.exe -File | Measure-Object Length -Sum).Sum }
$themes = Tree 'themes'
# bin\themes is counted with Radiant+
$sizes = [ordered]@{
    CoreSize         = (Get-Item (Join-Path $Root 'build\Release\RadiantPlugins.dll'), (Join-Path $Root 'build\Release\d3d9.dll') | Measure-Object Length -Sum).Sum
    TeamCreateSize   = Programs "$plugins\TeamCreate"
    RadiantPlusSize  = (Programs "$plugins\RadiantPlus") + (Tree 'plugins\RadiantPlus\dxvk') + 2 * $themes
    APEPlusSize      = (Programs "$plugins\APEPlus") + (Tree 'plugins\APEPlus\player3p') + (Tree 'plugins\APEPlus\skylight') + (Tree 'plugins\APEPlus\deffiles') + $themes
    LauncherPlusSize = Programs "$plugins\LauncherPlus"
    PlayTestSize     = (Programs "$plugins\PlayTest") + $(if (Test-Path "$plugins\WalkMode") { (Programs "$plugins\WalkMode") + (Tree 'plugins\WalkMode\player3p') } else { 0 })
}
New-Item -ItemType Directory -Force (Split-Path $Out) | Out-Null
$sizes.GetEnumerator() | ForEach-Object { '#define {0} {1}' -f $_.Key, $_.Value } | Set-Content -LiteralPath $Out -Encoding ascii
