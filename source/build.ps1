param([string] $OutDir = (Join-Path $PSScriptRoot '../build'))
$ErrorActionPreference = 'Stop'
$compiler = (Get-Command g++.exe).Source
$project = Split-Path -Parent $PSScriptRoot
$null = New-Item -ItemType Directory -Force -Path $OutDir
$destination = (Resolve-Path -LiteralPath $OutDir).Path
# Keep source arguments relative for MinGW, including in a Unicode workspace.
$root = 'source'
$oldTemp, $oldTmp, $oldTmpDir = $env:TEMP, $env:TMP, $env:TMPDIR
Push-Location -LiteralPath $project
try {
    $dir = Resolve-Path -LiteralPath $destination -Relative
    if ($dir -match '[^\x00-\x7F]') { $dir = 'build/compiled' }
    $null = New-Item -ItemType Directory -Force -Path "$dir/tmp"
    $env:TEMP = $env:TMP = $env:TMPDIR = "$dir/tmp"
    $flags = @(
        # Keep temporary staging paths and the link time out of PE files.
        '-Wl,--no-insert-timestamp',
        '-std=c++20','-O2','-Wall','-Wextra',
        '-ffunction-sections','-fdata-sections',
        '-fstack-protector-strong','-static','-s',
        '-Wl,--gc-sections','-Wl,--nxcompat','-Wl,--dynamicbase','-Wl,--high-entropy-va'
    )
    & $compiler @flags '-DNOMINMAX' '-D_WIN32_WINNT=0x0A00' "$root/app_identity.cpp" "$root/accounting.cpp" "$root/checks.cpp" -o "$dir/FlowScope.Checks.exe" '-lws2_32'
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    & "$dir/FlowScope.Checks.exe"
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    & $compiler @flags '-DNOMINMAX' '-DUNICODE' '-D_UNICODE' '-D_WIN32_WINNT=0x0A00' "$root/app_identity.cpp" "$root/accounting.cpp" "$root/collector.cpp" "$root/collector-check.cpp" -o "$dir/Collector.Checks.exe" '-liphlpapi' '-lws2_32' '-lole32' '-ladvapi32'
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    & "$dir/Collector.Checks.exe"
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    & $compiler @flags '-DNOMINMAX' '-DUNICODE' '-D_UNICODE' '-D_WIN32_WINNT=0x0A00' "$root/app_identity.cpp" "$root/history.cpp" "$root/history-check.cpp" -o "$dir/History.Checks.exe"
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    & "$dir/History.Checks.exe"
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    & $compiler @flags '-DNOMINMAX' '-DUNICODE' '-D_UNICODE' '-D_WIN32_WINNT=0x0A00' "$root/updater.cpp" "$root/platform.cpp" "$root/updater-check.cpp" -o "$dir/Updater.Checks.exe" '-lws2_32' '-lole32' '-loleaut32' '-lcrypt32' '-ltaskschd' '-luuid' '-ladvapi32' '-lshell32'
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    & "$dir/Updater.Checks.exe"
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    & $compiler @flags '-DNOMINMAX' '-DUNICODE' '-D_UNICODE' '-D_WIN32_WINNT=0x0A00' "$root/markdown-check.cpp" -o "$dir/Markdown.Checks.exe"
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    & "$dir/Markdown.Checks.exe"
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    & "$root/make-icon.ps1" -Path "$dir/flowscope.ico" -SourcePng "$root/app_icon.png"
    & (Get-Command windres.exe).Source --codepage=65001 -I $dir -I $root "$root/app.rc" "$dir/FlowScope.res.o"
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    & $compiler @flags '-municode' '-mwindows' '-DNOMINMAX' '-DUNICODE' '-D_UNICODE' '-D_WIN32_WINNT=0x0A00' "$root/app_identity.cpp" "$root/accounting.cpp" "$root/collector.cpp" "$root/history.cpp" "$root/platform.cpp" "$root/updater.cpp" "$root/ui.cpp" "$dir/FlowScope.res.o" '-o' "$dir/FlowScope.exe" '-liphlpapi' '-lws2_32' '-ldwmapi' '-lcomctl32' '-lcomdlg32' '-ladvapi32' '-lgdi32' '-lgdiplus' '-lshell32' '-lole32' '-loleaut32' '-lcrypt32' '-ltaskschd' '-luuid'
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    if ((Resolve-Path -LiteralPath $dir).Path -ne $destination) {
        Get-ChildItem -LiteralPath $dir -File | Where-Object Extension -in '.exe','.ico','.o' |
            Copy-Item -Destination $destination -Force
    }
} finally {
    $env:TEMP, $env:TMP, $env:TMPDIR = $oldTemp, $oldTmp, $oldTmpDir
    Pop-Location
}
