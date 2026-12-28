param(
    [switch]$Clean,
    [ValidateSet('hid_acm', 'hid_uac_acm', 'hid_acm_bridge', 'hid_ecm_bridge', 'hid_uac_ecm',
                 'hid_acm_ecm', 'hid_acm_ecm_bridge', 'hid_ncm_bridge', 'hid_acm_ncm_bridge')]
    [string]$UsbWorkMode = 'hid_acm_ncm_bridge'
)

$ErrorActionPreference = 'Stop'

$scriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$repoRoot = Split-Path -Parent $scriptDir

# Build output directory
$buildDir = Join-Path $repoRoot "build"

# Copy the built firmware to obj/ for MounRiver Studio compatibility
$objDir = Join-Path $repoRoot "obj"
if (Test-Path $objDir) {
    $binFile = Join-Path $buildDir "openterface-km-firmware.bin"
    $hexFile = Join-Path $buildDir "openterface-km-firmware.hex"
    $elfFile = Join-Path $buildDir "openterface-km-firmware.elf"

    if (Test-Path $binFile) {
        Copy-Item $binFile (Join-Path $objDir "openterface-km-firmware.bin") -Force
        Write-Host "Copied firmware binary to obj/"
    }
}

# Run the standalone build
$buildScript = Join-Path $scriptDir "build_firmware.sh"
if (-not (Test-Path $buildScript)) {
    throw "Build script not found: $buildScript"
}

Write-Host "Building firmware..."
if ($Clean) {
    if (Test-Path $buildDir) {
        Remove-Item $buildDir -Recurse -Force
    }
}

$env:USB_WORK_MODE = $UsbWorkMode
& bash $buildScript
exit $LASTEXITCODE
