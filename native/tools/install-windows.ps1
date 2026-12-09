<#
.SYNOPSIS
Build and install Relay Native for the current Windows x64 user.
.DESCRIPTION
Requires Visual Studio 2022/2025 C++ Build Tools with an x64 SDK, LLVM 20,
Python 3.12, Git, GitHub CLI and 7-Zip (unless -QtDir supplies Qt 6.11.1).
Build tools and Qt are cached; Qt and the MSVC runtime are deployed with Relay.
Git and gh remain external unless -Runtimes points at fetch_runtimes.py output.
No administrator privileges or login are requested.
#>
[CmdletBinding()]
param(
    [string]$Source = (Split-Path -Parent (Split-Path -Parent $PSScriptRoot)),
    [string]$QtDir = '',
    [string]$InstallDirectory = '',
    [switch]$NoOpen,
    [string]$Runtimes = ''
)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
if ([Environment]::OSVersion.Platform -ne [PlatformID]::Win32NT -or
    ![Environment]::Is64BitOperatingSystem -or $env:PROCESSOR_ARCHITECTURE -ne 'AMD64') {
    throw 'Use an x64 PowerShell session on Windows x64.'
}
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio/Installer/vswhere.exe'
if (!(Test-Path -LiteralPath $vswhere)) {
    throw 'Install Visual Studio C++ Build Tools with the Desktop development with C++ workload and Windows SDK.'
}
$installations = @(& $vswhere -all -sort -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath)
if ($LASTEXITCODE -ne 0 -or $installations.Count -eq 0) { throw 'An x64 Visual Studio C++ toolchain and Windows SDK are required.' }
# MSVC 14.50+ (Visual Studio 2026) STL refuses Clang older than 22 (STL1000),
# so with LLVM 20 pick the newest installation carrying a compatible (< 14.50) toolset.
$vs = $null
$devCmdArguments = '-arch=amd64 -host_arch=amd64'
foreach ($candidate in $installations) {
    $msvcRoot = Join-Path $candidate 'VC/Tools/MSVC'
    $toolsets = @(Get-ChildItem -LiteralPath $msvcRoot -Directory -ErrorAction SilentlyContinue |
        ForEach-Object { try { [version]$_.Name } catch { $null } } | Where-Object { $_ } | Sort-Object -Descending)
    if ($toolsets.Count -eq 0 -or $toolsets[0] -lt [version]'14.50') {
        $vs = $candidate
        break
    }
    $compatible = @($toolsets | Where-Object { $_.Major -eq 14 -and $_.Minor -ge 40 -and $_.Minor -lt 50 })
    if ($compatible.Count -gt 0) {
        $vs = $candidate
        $devCmdArguments += " -vcvars_ver=$($compatible[0])"
        break
    }
}
if (!$vs) {
    throw 'Visual Studio 2026 needs the "MSVC v143 - VS 2022 C++ x64/x86 build tools (v14.4x)" component (or a side-by-side VS 2022 installation) for LLVM 20. Add it in the Visual Studio Installer.'
}
# Launch-VsDevShell.ps1 cannot pass -vcvars_ver; Enter-VsDevShell can.
Import-Module (Join-Path $vs 'Common7/Tools/Microsoft.VisualStudio.DevShell.dll')
Enter-VsDevShell -VsInstallPath $vs -SkipAutomaticLocation -DevCmdArguments $devCmdArguments
if (!(Get-Command python -ErrorAction SilentlyContinue)) {
    throw 'Install Python 3.12 and add it to PATH, then run this installer again.'
}
$arguments = @((Join-Path $PSScriptRoot 'install_windows.py'), '--source', $Source)
if ($QtDir) { $arguments += @('--qt-dir', $QtDir) }
if ($InstallDirectory) { $arguments += @('--install-directory', $InstallDirectory) }
if ($NoOpen) { $arguments += '--no-open' }
if ($Runtimes) { $arguments += @('--runtimes', $Runtimes) }
& python @arguments
if ($LASTEXITCODE -ne 0) { throw "Relay installation failed (exit $LASTEXITCODE). See the error above." }
