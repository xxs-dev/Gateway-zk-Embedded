param([string] $Executable, [string] $Profiles)

$ErrorActionPreference = 'Stop'
$OutputEncoding = [Text.UTF8Encoding]::new($false)
$schema = Join-Path $Profiles 'schema.json'
$live = Get-Content -LiteralPath "$PSScriptRoot/fixtures/commissioned.json" -Raw -Encoding utf8
$draft = Get-Content -LiteralPath "$Profiles/zhongke/draft.json" -Raw -Encoding utf8
$tronlong = Get-Content -LiteralPath "$Profiles/tronlong/draft.json" -Raw -Encoding utf8

# 两个校验器收到完全相同的原文，不能让序列化先把精度反例四舍五入。
function Test-Contract([string] $Name, [string] $Sample, [bool] $Expected) {
    $accepted = Test-Json -Json $Sample -SchemaFile $schema -ErrorAction SilentlyContinue
    $answer = $Sample | & $Executable --profile
    if ($LASTEXITCODE -ne 0 -or $answer -notin 'accept','reject' -or
        $accepted -ne $Expected -or ($answer -eq 'accept') -ne $Expected) {
        throw "$Name 预期 $Expected，Schema $accepted，C++ $answer"
    }
    Write-Output "PAIR $Name $answer"
}
function Test-Change([string] $Name, [string] $Source, [string] $Old, [string] $New, [bool] $Expected) {
    if (!$Source.Contains($Old)) { throw "缺少替换项 $Name" }
    Test-Contract $Name ($Source.Replace($Old, $New)) $Expected
}

Test-Contract zhongke-draft $draft $true
Test-Contract tronlong-v11 $tronlong $true
Test-Contract mock-commissioned $live $true
$minimal = $draft | ConvertFrom-Json
$minimal.serial = @(@{aliases=@();enabled=$true})
Test-Contract draft-serial-minimal ($minimal | ConvertTo-Json -Depth 20) $false
$minimal.serial[0].enabled = $false
$minimal.can = @(@{fdVerified=$false;manageInterface=$true;startupWrites=$false})
Test-Contract draft-can-minimal ($minimal | ConvertTo-Json -Depth 20) $false
$minimal.can[0].manageInterface = $false
Test-Contract draft-disabled-minimal ($minimal | ConvertTo-Json -Depth 20) $true
$minimal.serial += $minimal.serial[0]
Test-Contract draft-serial-duplicate ($minimal | ConvertTo-Json -Depth 20) $false
$minimal.serial = @()
$minimal.can += $minimal.can[0]
Test-Contract draft-can-duplicate ($minimal | ConvertTo-Json -Depth 20) $false
$gpio = $live.Replace('"pca9555"', '"gpio-chip"').Replace('"NCA9555"', 'null')
Test-Contract gpio-chip $gpio $true
Test-Change gpio-chip-code $gpio '"offset": 4' '"offset":4,"code":256' $false
Test-Change draft-serial $draft '"enabled": false' '"enabled": true' $false
Test-Change draft-can-manage $draft '"manageInterface": false' '"manageInterface": true' $false
Test-Change draft-can-startup $draft '"startupWrites": false' '"startupWrites": true' $false
Test-Change draft-can-fd $draft '"fdVerified": false' '"fdVerified": true,"fdEnabled":true,"dataBitrate":1000000' $false
Test-Change draft-write $draft '"writable": false' '"writable": true' $false
Test-Change keys-gpio $live '"code": 256' '"code":256,"chipLabel":"mock","offset":2' $false
Test-Change keys-null $live '"code": 256' '"code":256,"chipLabel":null,"offset":null' $true
Test-Change gpio-code $live '"offset": 4' '"offset":4,"code":256' $false
Test-Change gpio-device $live '"offset": 4' '"offset":4,"deviceName":"keys"' $false
Test-Change gpio-nulls $live '"offset": 4' '"offset":4,"code":null,"deviceName":null' $true
Test-Change modem-alone $live '"candidate": null' '"candidate":"usb0"' $false
Test-Change at-alone $live '"atPort": null' '"atPort":"/dev/ttyUSB1"' $false
Test-Change modem-pair ($live.Replace('"candidate": null','"candidate":"usb0"')) '"atPort": null' '"atPort":"/dev/ttyUSB1"' $true
Test-Change placeholder-empty $draft '"digital": [' '"digital": [{},{},' $false
Test-Change placeholder-duplicate $draft '"digital": [' '"digital": [{"terminal":"DI9"},{"terminal":"DI9"},' $false
Test-Change empty-group $draft '"gpio": [' '"gpio": [{"chipLabel":"PA","offsets":[]},' $false
Test-Change illegal-label $draft '"gpio": [' '"gpio": [{"chipLabel":"../PA","offsets":[]},' $false
Test-Change illegal-group $draft '"gpio": [' '"gpio": [{"chipLabel":"../PA","offsets":[2]},' $false
foreach ($length in 60,160,161) {
    Test-Change "unicode-$length" $live 'Fixture' ('中' * $length) ($length -le 160)
}
foreach ($length in 160,161) {
    Test-Change "path-$length" $live '/dev/ttyAS16' ('/dev/tty'+('A' * ($length-9))+'1') ($length -eq 160)
    Test-Change "terminal-$length" $live '"DI1"' ('"DI'+('7' * ($length-2))+'"') ($length -eq 160)
}
Test-Change version-near $live '"schemaVersion": 1' '"schemaVersion":1.00000000000000001' $false
Test-Change offset-near $live '"offset": 4' '"offset":4.00000000000000001' $false
Test-Change exponent-fraction $live '"offset": 4' '"offset":400000000000000001e-17' $false
Test-Change exponent-integer $live '"offset": 4' '"offset":4000.00e-3' $true
Test-Change version-exact $live '"schemaVersion": 1' '"schemaVersion":1.0' $true
Test-Change version-unsupported $live '"schemaVersion": 1' '"schemaVersion":2' $false
Test-Change offset-high $live '"offset": 4' '"offset":16' $false
Test-Change offset-limit $live '"offset": 4' '"offset":15' $true
Test-Change offset-low $live '"offset": 4' '"offset":0' $true
Test-Change offset-negative $live '"offset": 4' '"offset":-1' $false
Test-Change missing-safe $live '"safeValue": false' '"safeValue":null' $false
Test-Change missing-fd $live '"fdVerified": true' '"fdVerified":false' $false
Test-Change missing-ioctl $live 'hardware-auto' 'rs485-ioctl' $false
Test-Change unknown-backend $live 'pca9555' 'external' $false
Test-Change wiring-unknown $tronlong '"wiring": {' '"wiring": {"unknown":[],' $false
Test-Change pin-unknown $tronlong '"pin": "PA0"' '"pin":"PJ10"' $false
