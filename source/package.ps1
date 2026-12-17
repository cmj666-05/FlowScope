# One patch increment per successful package. Use build.ps1 for local builds.
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$header = Join-Path $PSScriptRoot 'version.hpp'
$source = [IO.File]::ReadAllText($header)
$parts = foreach ($part in 'MAJOR','MINOR','PATCH') {
    $match = [regex]::Matches($source, "(?m)^#define FLOWSCOPE_VER_$part (\d+)\r?$")
    if ($match.Count -ne 1) { throw "Invalid FLOWSCOPE_VER_$part in version.hpp" }
    [int]$match[0].Groups[1].Value
}
$old = $parts -join '.'
if ($parts[2] -ge 65535) { throw 'Patch version exceeds the Windows version resource limit.' }
$next = "$($parts[0]).$($parts[1]).$($parts[2]+1)"
$tag = "v$next"
$notes = Join-Path $root "docs/CHANGELOG-$tag.md"
$dist = Join-Path $root 'dist'
$package = Join-Path $dist "FlowScope-$tag.exe"
if (Test-Path -LiteralPath $package) { throw "Package already exists: $package" }
if (!(Test-Path -LiteralPath $notes) -or (Get-Content -LiteralPath $notes -First 1) -ne "# FlowScope $tag") {
    throw "Add release notes for $tag to $notes before packaging."
}
$originals = @{ $header = $source }
$updated = @{ $header = $source.Replace("FLOWSCOPE_VER_PATCH $($parts[2])", "FLOWSCOPE_VER_PATCH $($parts[2]+1)") }
foreach ($file in 'README.md','README.en.md') {
    $path = Join-Path $root $file
    $originals[$path] = [IO.File]::ReadAllText($path)
    $text = $originals[$path].Replace("v$old", $tag)
    foreach ($link in "flowscope/FlowScope-$tag.exe", "releases/download/$tag/FlowScope-$tag.exe", "docs/CHANGELOG-$tag.md") {
        if (!$text.Contains($link)) { throw "$file is missing $link" }
    }
    $updated[$path] = $text
}

$buildDir = Join-Path $root "build/$tag"
$exe = Join-Path $buildDir 'FlowScope.exe'
Write-Output "Packaging FlowScope $old -> $next"
try {
    foreach ($path in $updated.Keys) { [IO.File]::WriteAllText($path, $updated[$path]) }
    & pwsh.exe -NoProfile -File (Join-Path $PSScriptRoot 'build.ps1') -OutDir $buildDir
    if ($LASTEXITCODE -ne 0) { throw "Build failed with exit code $LASTEXITCODE" }
    $info = (Get-Item -LiteralPath $exe).VersionInfo
    if ($info.ProductVersion -ne $next -or $info.FileVersion -ne "$next.0") {
        throw "Expected $next but found $($info.ProductVersion) / $($info.FileVersion)"
    }
    $null = New-Item -ItemType Directory -Force -Path $dist
    [IO.File]::Copy($exe, $package, $false)
} catch {
    foreach ($path in $originals.Keys) {
        if ([IO.File]::ReadAllText($path) -ceq $updated[$path]) {
            [IO.File]::WriteAllText($path, $originals[$path])
        }
    }
    throw
}
Copy-Item -LiteralPath $package -Destination (Join-Path $dist 'FlowScope.exe') -Force
Get-FileHash -LiteralPath $package -Algorithm SHA256 | Format-List
