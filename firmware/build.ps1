param([string]$BuildDirectory = 'build')
$ErrorActionPreference = 'Stop'
$idfRoot = if ($env:IDF_PATH) { $env:IDF_PATH } else { Join-Path $env:USERPROFILE 'esp\esp-idf' }
$exportScript = Join-Path $idfRoot 'export.ps1'
if (-not (Test-Path -LiteralPath $exportScript)) {
    throw "ESP-IDF export.ps1 not found: $exportScript"
}
Set-Location -LiteralPath $PSScriptRoot
& $exportScript
if (!$?) { throw 'ESP-IDF activation failed' }

$airDefaults = Get-Content -LiteralPath 'sdkconfig.defaults'
$airDefaults += @(
    'CONFIG_LUMA_WIFI_PRODUCT=y',
    'CONFIG_BT_ENABLED=y',
    'CONFIG_BT_NIMBLE_ROLE_CENTRAL=y',
    'CONFIG_BT_NIMBLE_ROLE_OBSERVER=y',
    'CONFIG_BT_CTRL_BLE_SCAN=y',
    'CONFIG_BT_NIMBLE_TRANSPORT_EVT_COUNT=12',
    'CONFIG_BT_NIMBLE_TRANSPORT_EVT_DISCARD_COUNT=4',
    'CONFIG_MQTT_SKIP_PUBLISH_IF_DISCONNECTED=y',
    'CONFIG_MQTT_OUTBOX_EXPIRED_TIMEOUT_MS=30000',
    'CONFIG_ESP_COEX_SW_COEXIST_ENABLE=y',
    'CONFIG_BT_NIMBLE_NVS_PERSIST=y',
    'CONFIG_BT_NIMBLE_HANDLE_REPEAT_PAIRING_DELETION=y',
    'CONFIG_MBEDTLS_CERTIFICATE_BUNDLE_DEFAULT_FULL=y',
    'CONFIG_MBEDTLS_CERTIFICATE_BUNDLE_DEFAULT_CMN=n',
    'CONFIG_LOG_DEFAULT_LEVEL_WARN=y',
    'CONFIG_LOG_DEFAULT_LEVEL=2'
)
New-Item -ItemType Directory -Force -Path $BuildDirectory | Out-Null
$airDefaultsFile = (Join-Path $PSScriptRoot "$BuildDirectory/luma.defaults").Replace('\', '/')
[System.IO.File]::WriteAllLines($airDefaultsFile, $airDefaults, [System.Text.UTF8Encoding]::new($false))

idf.py -B $BuildDirectory -D "SDKCONFIG=$BuildDirectory/sdkconfig" -D "SDKCONFIG_DEFAULTS=$airDefaultsFile" build
exit $LASTEXITCODE
