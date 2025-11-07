param(
    [ValidateSet("Release", "Debug")]
    [string]$Configuration = "Release",

    [string]$OutputDir = "bin",

    [switch]$Verbose
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

$zig = "zig"

try {
    $zigVersion = & $zig version
    if ($Verbose) {
        Write-Host "zig version $zigVersion"
    }
} catch {
    Write-Error "Failed to invoke 'zig'. Ensure zig is installed and on PATH."
    exit 1
}

$arch = [System.Runtime.InteropServices.RuntimeInformation]::OSArchitecture
switch ($arch) {
    "X64" { $archFolder = "x64" }
    "Arm64" { $archFolder = "arm64" }
    "X86" { $archFolder = "x86" }
    default {
        Write-Error "Unsupported architecture '$arch'."
        exit 1
    }
}

$windowsKitLibRoot = "C:\Program Files (x86)\Windows Kits\10\Lib"
if (-not (Test-Path $windowsKitLibRoot)) {
    Write-Error "Windows 10 SDK libraries not found at '$windowsKitLibRoot'. Install the Windows SDK."
    exit 1
}

$sdkVersion = Get-ChildItem $windowsKitLibRoot -Directory |
    Sort-Object Name -Descending |
    Select-Object -First 1 -ExpandProperty Name

if (-not $sdkVersion) {
    Write-Error "Unable to determine Windows SDK version in '$windowsKitLibRoot'."
    exit 1
}

$umLibPath = Join-Path $windowsKitLibRoot "$sdkVersion/um/$archFolder"
$ucrtLibPath = Join-Path $windowsKitLibRoot "$sdkVersion/ucrt/$archFolder"

if (-not (Test-Path $umLibPath)) {
    Write-Error "UM library path not found: $umLibPath"
    exit 1
}

if (-not (Test-Path $ucrtLibPath)) {
    Write-Error "UCRT library path not found: $ucrtLibPath"
    exit 1
}

$cFlags = @("-std=c11")
switch ($Configuration) {
    "Debug" { $cFlags += "-g" }
    "Release" { $cFlags += "-O2" }
}

$libraries = @("ole32", "avrt", "mmdevapi")
$libFlags = @("-L`"$umLibPath`"", "-L`"$ucrtLibPath`"") + ($libraries | ForEach-Object { "-l$_" })

if (-not (Test-Path $OutputDir)) {
    New-Item -ItemType Directory -Path $OutputDir | Out-Null
}

$outputPath = Join-Path $OutputDir "audio_limit.exe"

$arguments = @("cc") +
    $cFlags +
    @("src/main.c", "-o", $outputPath) +
    $libFlags

if ($Verbose) {
    Write-Host "Running: $zig $($arguments -join ' ')"
}

& $zig @arguments
$exit = $LASTEXITCODE

if ($exit -ne 0) {
    Write-Error "zig cc failed with exit code $exit"
    exit $exit
} else {
    Write-Host "Built $outputPath"
}

