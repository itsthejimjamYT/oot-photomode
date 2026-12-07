# Builds the release folder + zip from dist\ (run .\build.ps1 core first).
# Only the files a player needs go in: never the developer's own ini, logs, crash dumps, pdb, the pose bank (game data),
# the catalog csv (game names), saved states or the loader install list.
#   .\tools\make_release.ps1 [-Version 2.0.0]
param([string]$Version = "2.0.0")
$ErrorActionPreference = "Stop"
$root = Split-Path $PSScriptRoot -Parent
$dist = Join-Path $root "dist"
$name = "Legend Of Zelda OOT Remake Photomode $Version"
$out = Join-Path $root "build\release\$name"
$zip = Join-Path $root "build\release\$name.zip"

$files = @(
    @{ From = "$dist\Legend Of Zelda OOT Remake Photomode.exe"; To = "Legend Of Zelda OOT Remake Photomode.exe" },
    @{ From = "$dist\pm_core.dll";                              To = "pm_core.dll" },
    @{ From = "$dist\loader\winmm.dll";                         To = "loader\winmm.dll" },
    @{ From = "$root\photomode.ini";                            To = "photomode.ini" },   # the clean template, not dist's
    @{ From = "$root\release\README.txt";                       To = "README.txt" },
    @{ From = "$root\release\Uninstall.cmd";                    To = "Uninstall.cmd" },
    @{ From = "$root\release\THIRD_PARTY_NOTICES.txt";          To = "THIRD_PARTY_NOTICES.txt" }
)
foreach ($f in $files) { if (-not (Test-Path -LiteralPath $f.From)) { throw "missing: $($f.From)" } }

# The ini template must not carry a personal folder.
$ini = Get-Content -LiteralPath "$root\photomode.ini" -Raw
if ($ini -match '(?m)^[ \t]*output_dir[ \t]*=[ \t]*[^\s;]') { throw "photomode.ini template has an output_dir set" }

if (Test-Path -LiteralPath $out) { Remove-Item -LiteralPath $out -Recurse -Force }
New-Item -ItemType Directory -Force -Path (Join-Path $out "loader") | Out-Null
foreach ($f in $files) { Copy-Item -LiteralPath $f.From -Destination (Join-Path $out $f.To) }
$lic = Join-Path $root "LICENSE.txt"
if (Test-Path -LiteralPath $lic) { Copy-Item -LiteralPath $lic -Destination (Join-Path $out "LICENSE.txt") }
else { Write-Warning "No LICENSE.txt in the project yet: the release has no licence for photomode's own code." }

# Nothing personal may be inside the binaries' strings either.
$list = Join-Path $PSScriptRoot 'personal_strings.txt'  # (private, not in git: one string per line)
$bad = if (Test-Path -LiteralPath $list) { Get-Content -LiteralPath $list | Where-Object { $_.Trim() -and $_ -ne 'the developer' } } else { Write-Warning 'no tools\personal_strings.txt: binaries not checked for personal paths'; @() }
foreach ($bin in Get-ChildItem -LiteralPath $out -Recurse -File) {
    $text = [System.Text.Encoding]::Unicode.GetString([IO.File]::ReadAllBytes($bin.FullName)) + [System.Text.Encoding]::ASCII.GetString([IO.File]::ReadAllBytes($bin.FullName))
    foreach ($b in $bad) { if ($text.IndexOf($b, [StringComparison]::OrdinalIgnoreCase) -ge 0) { Write-Warning "$($bin.Name) contains '$b'" } }
}

if (Test-Path -LiteralPath $zip) { Remove-Item -LiteralPath $zip -Force }
Compress-Archive -Path (Join-Path $out "*") -DestinationPath $zip
Get-ChildItem -LiteralPath $out -Recurse -File | ForEach-Object { "{0,10:N0}  {1}" -f $_.Length, $_.FullName.Substring($out.Length + 1) }
"zip: $zip ({0:N1} MB)" -f ((Get-Item -LiteralPath $zip).Length / 1MB)
