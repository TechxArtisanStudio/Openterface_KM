# Retain the old arguments so existing callers get a useful refusal.
param(
    [switch]$NoBle,
    [switch]$NoReset,
    [switch]$DryRun,
    [switch]$Help,
    [string]$CompilerPath = "",
    [string]$Firmware = "",
    [string]$FlashTool = "auto",
    [Parameter(Position=0)]
    [ValidateSet('kvmgo', 'minikvm', 'keymod-plus', 'keymod-mini', '')]
    [string]$Target = ""
)

# A Windows build can leave an older full image beside the new application.
# Do not chain a product lookup or forward a file to a separate tool.
$message = "This combined helper is retired. Windows builds only produce the application at 0x7000. " +
           "Verify the matching -full.bin from CI or build.sh and use tools\flash.ps1 separately."
if ($Help) {
    Write-Output $message
    exit 0
}
Write-Error $message
exit 1
