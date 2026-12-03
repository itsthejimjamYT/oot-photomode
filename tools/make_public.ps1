# Makes the clean source folder for the PUBLIC repository from the files git tracks here.
# Only what is needed to build and understand the photo mode goes in: no project notes, no history
# file, no lab or reverse-engineering scripts, no other games' adapters.
#   .\tools\make_public.ps1            -> build\public\zelda-oot-photomode
# It refuses to finish if anything personal is found in the result.
$ErrorActionPreference = "Stop"
$root = Split-Path $PSScriptRoot -Parent
$out = Join-Path $root "build\public\zelda-oot-photomode"

$keep = @('core/', 'common/', 'loader/', 'launcher/', 'cmake/', 'third_party/', 'tests/', 'release/',
          'CMakeLists.txt', 'CMakePresets.json', 'vcpkg.json', 'build.ps1', 'photomode.ini', 'LICENSE.txt',
          'tools/make_release.ps1', 'tools/make_public.ps1', 'tools/gen_proxy_exports.ps1')
$drop = @('tests/dof_compare.ps1', 'tests/dof_compare.py', 'launcher/test_engine_support.ps1', 'release/REPO_README.md')

Push-Location $root
try { $tracked = & git ls-files } finally { Pop-Location }
$files = $tracked | Where-Object { $f = $_; ($keep | Where-Object { $f -eq $_ -or $f.StartsWith($_) }) -and ($drop -notcontains $f) }

if (Test-Path -LiteralPath $out) {
    Get-ChildItem -LiteralPath $out -Force | Where-Object { $_.Name -ne '.git' } | Remove-Item -Recurse -Force
}
foreach ($f in $files) {
    $to = Join-Path $out ($f -replace '/', '\')
    New-Item -ItemType Directory -Force -Path (Split-Path $to -Parent) | Out-Null
    Copy-Item -LiteralPath (Join-Path $root ($f -replace '/', '\')) -Destination $to
}
Copy-Item -LiteralPath "$root\release\REPO_README.md" -Destination "$out\README.md"
Set-Content -LiteralPath "$out\.gitignore" -Encoding ascii -Value @('build/', 'dist/', '*.log', 'build.local.ps1')

# Nothing personal may be in it.
# (the list of what counts as personal is itself private: tools\personal_strings.txt, one per line, not in git)
$list = Join-Path $PSScriptRoot 'personal_strings.txt'
if (-not (Test-Path -LiteralPath $list)) { throw "missing ${list}: cannot check the result" }
$bad = Get-Content -LiteralPath $list | Where-Object { $_.Trim() }
$hits = @()
foreach ($file in Get-ChildItem -LiteralPath $out -Recurse -File | Where-Object { $_.FullName -notlike "$out\.git\*" }) {
    $text = [IO.File]::ReadAllText($file.FullName)
    foreach ($b in $bad) {
        if ($text.IndexOf($b, [StringComparison]::Ordinal) -ge 0) { $hits += "{0}: '{1}'" -f $file.FullName.Substring($out.Length + 1), $b }
    }
}
"{0} files in {1}" -f $files.Count, $out
if ($hits) { $hits | ForEach-Object { Write-Warning $_ }; throw "personal text found: fix it before publishing" }
"clean: nothing personal found"
