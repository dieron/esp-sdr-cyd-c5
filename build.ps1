# Rebuild firmware\esp-sdr-cyd-c5.bin (complete image, flash at 0x0).
#
# Builds happen in C:\esp (short path, not in a cloud-synced folder: syncing
# corrupts git object stores, and long paths break Windows builds). -Root moves it. If the
# working copy is missing, this recreates it from the pinned esp-sdr commit
# and applies patches\esp-sdr-cyd-c5.patch.
param(
    [string]$Root = 'C:\esp',
    # Display SPI clock: 40 (default) or 80 if the panel copes; 20 is RockBase's demo setting.
    [int]$SpiMHz = 40
)
$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot
$sdr = Join-Path $Root 'esp-sdr-c5'
$idf = Join-Path $Root 'idf'
$sdrCommit = '89193f1190dd0f1f105e69bf29d2699ed8bf48a9'  # ESPARGOS/esp-sdr main, 2026-11-08
$idfCommit = '25fe69f946311abdaf9ad56591f25fedbc20ac98'  # pinned by esp-sdr firmware-targets.json (IDF 6.2-dev)

if (-not (Test-Path $idf)) {
    git init -q $idf
    git -C $idf remote add origin https://github.com/espressif/esp-idf.git
    git -C $idf fetch -q --depth 1 origin $idfCommit
    git -C $idf checkout -q FETCH_HEAD
    git -C $idf submodule update --init --recursive --depth 1 --jobs 8
    & "$idf\install.ps1" esp32c5
}
if (-not (Test-Path $sdr)) {
    git clone https://github.com/ESPARGOS/esp-sdr $sdr
    git -C $sdr checkout -q -b cyd-c5 $sdrCommit
    git -C $sdr submodule update --init --depth 1
    git -C $sdr apply --whitespace=nowarn (Join-Path $here 'patches\esp-sdr-cyd-c5.patch')
}

. "$idf\export.ps1" | Out-Null
$env:IDF_COMPONENT_MANAGER = '0'
Push-Location $sdr
try {
    idf.py -B build-cyd -DIDF_TARGET=esp32c5 '-DSDKCONFIG=build-cyd/sdkconfig' `
        '-DSDKCONFIG_DEFAULTS=sdkconfig.defaults.esp32c5;sdkconfig.defaults.cyd' `
        -DESP_SDR_CYD=ON "-DCYD_LCD_SPI_MHZ=$SpiMHz" `
        -DRING_PROBE=OFF -DSAMPLE_RATE_PROBE=OFF -DFILTER_REGISTER_PROBE=OFF build
    if ($LASTEXITCODE) { throw "idf.py failed ($LASTEXITCODE)" }
    $fw = Join-Path $here 'firmware'
    New-Item -ItemType Directory -Force $fw | Out-Null
    Push-Location build-cyd
    try {
        python -m esptool --chip esp32c5 merge-bin -o (Join-Path $fw 'esp-sdr-cyd-c5.bin') '@flash_args'
        if ($LASTEXITCODE) { throw "merge-bin failed ($LASTEXITCODE)" }
    } finally { Pop-Location }
    Copy-Item build-cyd\esp_sdr.bin (Join-Path $fw 'esp-sdr-cyd-c5-app.bin') -Force
    New-Item -ItemType Directory -Force (Join-Path $here 'src\main\cyd') | Out-Null
    Copy-Item main\cyd\* (Join-Path $here 'src\main\cyd') -Force
    Copy-Item sdkconfig.defaults.cyd (Join-Path $here 'src') -Force
    git add -N main/cyd sdkconfig.defaults.cyd
    # Let git write the file: piping through PowerShell rewrites line endings.
    $patch = Join-Path $here 'patches\esp-sdr-cyd-c5.patch'
    git diff --binary "--output=$patch" $sdrCommit -- .
    if ($LASTEXITCODE) { throw "git diff failed ($LASTEXITCODE)" }
    Write-Host "firmware\esp-sdr-cyd-c5.bin updated (display SPI $SpiMHz MHz)"
} finally {
    Pop-Location
}
