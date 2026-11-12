# Flash firmware\esp-sdr-cyd-c5.bin to the NM-CYD-C5 at 0x0.
#
#   .\flash.ps1 COM7            # flash (backs up the whole 16 MB flash first, once)
#   .\flash.ps1 COM7 -NoBackup
#   .\flash.ps1 COM7 -Restore backup\nm-cyd-c5-factory-....bin
#
# Either USB-C port works: the native USB port (USB-Serial/JTAG) or the CH340
# one. The first run saves the factory firmware (ESP-Claw) to backup\ so it can
# be put back with -Restore.
param(
    [Parameter(Mandatory = $true)][string]$Port,
    [switch]$NoBackup,
    [string]$Restore,
    [string]$Image = (Join-Path $PSScriptRoot 'firmware\esp-sdr-cyd-c5.bin'),
    [string]$Root = 'C:\esp'
)
$ErrorActionPreference = 'Stop'
. (Join-Path $Root 'idf\export.ps1') | Out-Null
$backupDir = Join-Path $PSScriptRoot 'backup'

if ($Restore) {
    python -m esptool --chip esp32c5 -p $Port -b 921600 write-flash 0x0 $Restore
    exit $LASTEXITCODE
}
if (-not $NoBackup -and -not (Get-ChildItem $backupDir -Filter 'nm-cyd-c5-factory-*.bin' -ErrorAction SilentlyContinue)) {
    New-Item -ItemType Directory -Force $backupDir | Out-Null
    $out = Join-Path $backupDir ("nm-cyd-c5-factory-{0:yyyyMMdd-HHmm}.bin" -f (Get-Date))
    Write-Host "Backing up the factory firmware (16 MB, a few minutes) to $out"
    python -m esptool --chip esp32c5 -p $Port -b 921600 read-flash 0 0x1000000 $out
    if ($LASTEXITCODE) { throw "backup failed ($LASTEXITCODE)" }
}
python -m esptool --chip esp32c5 -p $Port -b 921600 write-flash 0x0 $Image
exit $LASTEXITCODE
