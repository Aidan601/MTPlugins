# Takes APE+'s copies of stock anims out again where the user's gdt.db has the asset under its own name.
# Any failure leaves the full set.
# Usage: skip_owned.ps1 <BO3 folder>
param([Parameter(Mandatory)][string]$Root)
$ErrorActionPreference = 'Stop'
$latin1 = [Text.Encoding]::GetEncoding(28591)
$own = Join-Path $Root 'source_data\_apeplus'
$animGdt = Join-Path $own 'apeplus.gdt'
$knifeGdt = Join-Path $own 'apeplus_knife.gdt'
$animDir = Join-Path $Root 'xanim_export\_apeplus'
$entry = '(?ms)^\t"apeplus_([^"\r\n]+)" \( "[^"]+" \)\r?\n\t\{.*?^\t\}\r?\n'

function Get-Rows([string]$Sql) {
    $cmd = $script:db.CreateCommand()
    $cmd.CommandText = $Sql
    $reader = $cmd.ExecuteReader()
    try {
        while ($reader.Read()) {
            $row = @{}
            for ($i = 0; $i -lt $reader.FieldCount; $i++) { $row[$reader.GetName($i)] = [string]$reader.GetValue($i) }
            $row
        }
    } finally { $reader.Dispose() }
}

function Test-Export([string]$Dir, [string]$File) {
    $File -and (Test-Path -LiteralPath (Join-Path (Join-Path $Root $Dir) $File.Replace('\\', '\')) -PathType Leaf)
}

# the assets of one type with these names, from GDTs that are still on disk and not ours
function Get-Assets([string]$Type, [string[]]$Names, [string]$Columns) {
    if (!$Names) { return }
    $in = ($Names | ForEach-Object { "'" + $_.ToLowerInvariant().Replace("'", "''") + "'" }) -join ','
    Get-Rows ("SELECT lower(e.name) AS asset, g.name AS gdt, $Columns FROM _entity e JOIN _gdf f ON f.PK_id = e.FK_gdf JOIN _gdt g ON g.PK_id = e.FK_gdt " +
              "JOIN $Type t ON t._name = e.name WHERE f.name = '$Type' AND lower(e.name) IN ($in)") |
        Where-Object { $_.gdt -notlike '*\source_data\_apeplus\*' -and (Test-Path -LiteralPath $_.gdt -PathType Leaf) }
}

try {
    $file = Join-Path $Root 'gdtdb\gdt.db'
    if (!(Test-Path -LiteralPath $file)) { 'no gdt.db, everything stays'; exit 0 }
    Add-Type -Path (Join-Path $Root 'gdtdb\System.Data.SQLite.dll')
    $db = New-Object System.Data.SQLite.SQLiteConnection "Data Source=`"$file`";Version=3;Read Only=True;Default Timeout=5"
    $db.Open()
    try {
        if (Test-Path -LiteralPath $animGdt) {
            $text = [IO.File]::ReadAllText($animGdt, $latin1)
            $names = [regex]::Matches($text, $entry) | ForEach-Object { $_.Groups[1].Value }
            $have = @{}
            Get-Assets 'xanim' (@($names) + @($names | ForEach-Object { "apeplus_$_" })) 't.filename AS file' |
                Where-Object { Test-Export 'xanim_export' $_.file } | ForEach-Object { $have[($_.asset -replace '^apeplus_', '')] = $_.gdt }
        }
        $knife = $null
        if (Test-Path -LiteralPath $knifeGdt) {
            foreach ($type in 'meleeweapon', 'bulletweapon') {
                foreach ($w in @(Get-Assets $type @('knife', 'knife_zm', 'knife_mp', 'knife_cp') 't.meleeAnim AS anim, t.gunModel AS model')) {
                    if ($knife -or !$w.anim -or !$w.model) { continue }
                    $anim = @(Get-Assets 'xanim' @($w.anim) 't.filename AS file' | Where-Object { Test-Export 'xanim_export' $_.file })
                    $model = @(Get-Assets 'xmodel' @($w.model) 't.filename AS file' | Where-Object { Test-Export 'model_export' $_.file })
                    if ($anim -and $model) { $knife = $w }
                }
            }
        }
    } finally { $db.Close() }

    if ($have.Count) {
        $left = [regex]::Replace($text, $entry, { param($m) if ($have.ContainsKey($m.Groups[1].Value.ToLowerInvariant())) { '' } else { $m.Value } })
        if ([regex]::IsMatch($left, $entry)) { [IO.File]::WriteAllText($animGdt, $left, $latin1) }
        else {
            Remove-Item -LiteralPath $animGdt
            Remove-Item -LiteralPath (Join-Path $Root 'model_export\_apeplus\apeplus_player_rig.xmodel_bin') -ErrorAction SilentlyContinue
        }
        foreach ($name in $have.Keys) {
            Remove-Item -LiteralPath (Join-Path $animDir "apeplus_$name.xanim_bin") -ErrorAction SilentlyContinue
            "skipped apeplus_$name, already in $($have[$name])"
        }
    }
    if ($knife) {
        $names = [regex]::Matches([IO.File]::ReadAllText($knifeGdt, $latin1), '(?m)^\t"([^"]+)" \( "xanim\.gdf" \)') | ForEach-Object { $_.Groups[1].Value }
        Remove-Item -LiteralPath $knifeGdt
        foreach ($name in $names) { Remove-Item -LiteralPath (Join-Path $animDir "$name.xanim_bin") -ErrorAction SilentlyContinue }
        "skipped the knife, $($knife.asset) is already in $($knife.gdt)"
    }
    "done, $($have.Count) anims skipped"
    exit 0
} catch {
    "nothing more skipped: $($_.Exception.Message)"
    exit 1
}
