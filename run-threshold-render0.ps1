Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

$exePath = Join-Path $PSScriptRoot "bin\audio_limit.exe"

if (-not (Test-Path $exePath)) {
    Write-Error "Executable not found at '$exePath'. Build the project before running this script."
    exit 1
}

& $exePath --threshold -7 --render-index 0
$exitCode = $LASTEXITCODE

if ($exitCode -ne 0) {
    Write-Error "audio_limit exited with code $exitCode"
    exit $exitCode
}

