# Plain PowerShell tests; no Pester/module dependency and no serial access.
# Run: powershell -ExecutionPolicy Bypass -File install/tests/flash.Tests.ps1
# Or:  pwsh -File install/tests/flash.Tests.ps1
[Diagnostics.CodeAnalysis.SuppressMessageAttribute('PSUseDeclaredVarsMoreThanAssignments', '', Justification = 'The dynamically loaded backup reader uses temp, common and readCommand from this scope.')]
[Diagnostics.CodeAnalysis.SuppressMessageAttribute('PSUseShouldProcessForStateChangingFunctions', '', Justification = 'Tests create only disposable fixtures in their own temporary directory.')]
[Diagnostics.CodeAnalysis.SuppressMessageAttribute('PSAvoidGlobalVars', '', Justification = 'The prompt queue crosses invoked script scopes through a Read-Host test double and is removed in finally.')]
param()
$ErrorActionPreference = 'Stop'
$scriptPath = Join-Path (Split-Path $PSScriptRoot -Parent) 'flash.ps1'
$source = Get-Content -LiteralPath $scriptPath -Raw
$helpers = ($source -split '# BEGIN PURE HELPERS[^\r\n]*\r?\n', 2)[1] -split '# END PURE HELPERS', 2
. ([scriptblock]::Create($helpers[0]))
$folder = Join-Path ([IO.Path]::GetTempPath()) ('flash-tests-' + [guid]::NewGuid().ToString('N'))
[IO.Directory]::CreateDirectory($folder) | Out-Null
$script:checks = 0
# The partition-table address is the ESP32-S3 default, not a CSV partition.
$partitionTableOffset = '0x8000'
$regions = @{}
$csv = Join-Path (Split-Path (Split-Path $PSScriptRoot -Parent) -Parent) 'firmware/04_trip_logger/partitions.csv'
Get-Content -LiteralPath $csv | Where-Object { $_.Trim() -and -not $_.TrimStart().StartsWith('#') } | ForEach-Object {
    $cells = $_.Split(',') | ForEach-Object { $_.Trim() }
    $regions[$cells[0]] = @{ Offset = [Convert]::ToInt64($cells[3].Substring(2), 16); Size = [Convert]::ToInt64($cells[4].Substring(2), 16) }
}
$appStart = '0x{0:x}' -f $regions.factory.Offset
$appEnd = '0x{0:x}' -f ($regions.factory.Offset + $regions.factory.Size)
$nvsStart = '0x{0:x}' -f $regions.nvs.Offset

function Assert-Equal($Actual, $Expected) {
    if ($Actual -cne $Expected) { throw ("Expected '$Expected'; got '$Actual' at test line " + (Get-PSCallStack)[1].ScriptLineNumber) }
    $script:checks++
}
function Assert-Rejected([scriptblock]$Code) {
    $rejected = $false
    try { $null = & $Code } catch { $rejected = $true }
    Assert-Equal $rejected $true
}
function New-PartitionTable {
    param(
        [array]$Entries,
        [bool]$IncludeMd5 = $true,
        [int]$PadTo = 0xC00
    )
    $raw = New-Object Collections.Generic.List[byte]
    foreach ($entry in $Entries) {
        $buf = [byte[]]::new(32)
        $buf[0] = 0xAA; $buf[1] = 0x50
        $buf[2] = [byte]$entry.Type; $buf[3] = [byte]$entry.Subtype
        [Array]::Copy([BitConverter]::GetBytes([uint32]$entry.Offset), 0, $buf, 4, 4)
        [Array]::Copy([BitConverter]::GetBytes([uint32]$entry.Size), 0, $buf, 8, 4)
        $labelBytes = [Text.Encoding]::ASCII.GetBytes($entry.Name)
        [Array]::Copy($labelBytes, 0, $buf, 12, [Math]::Min($labelBytes.Length, 16))
        [Array]::Copy([BitConverter]::GetBytes([uint32]$entry.Flags), 0, $buf, 28, 4)
        $raw.AddRange($buf)
    }
    if ($IncludeMd5) {
        $md5Entry = [byte[]]::new(32)
        $md5Entry[0] = 0xEB; $md5Entry[1] = 0xEB
        for ($j = 2; $j -lt 16; $j++) { $md5Entry[$j] = 0xFF }
        $md5 = [Security.Cryptography.MD5]::Create()
        try { [byte[]]$digest = $md5.ComputeHash($raw.ToArray()) } finally { $md5.Dispose() }
        [Array]::Copy($digest, 0, $md5Entry, 16, 16)
        $raw.AddRange($md5Entry)
    }
    while ($raw.Count -lt $PadTo) { $raw.Add(0xFF) }
    return [byte[]]$raw.ToArray()
}
function New-StandardPartitionEntryList {
    param([long]$SpiffsOffset = 0x190000, [long]$SpiffsSize = 0x660000, [long]$CoredumpOffset = 0x7F0000)
    return @(
        @{ Name = 'nvs'; Type = 1; Subtype = 2; Offset = 0x9000; Size = 0x5000 },
        @{ Name = 'otadata'; Type = 1; Subtype = 0; Offset = 0xE000; Size = 0x2000 },
        @{ Name = 'factory'; Type = 0; Subtype = 0; Offset = 0x10000; Size = 0x180000 },
        @{ Name = 'spiffs'; Type = 1; Subtype = 0x82; Offset = $SpiffsOffset; Size = $SpiffsSize },
        @{ Name = 'coredump'; Type = 1; Subtype = 3; Offset = $CoredumpOffset; Size = 0x10000 }
    )
}
function New-Fixture {
    param(
        [byte[]]$PartitionBytes = $null,
        [string]$Version = 'v0.08+0123456789'
    )
    if ($null -eq $PartitionBytes) {
        $PartitionBytes = New-PartitionTable -Entries (New-StandardPartitionEntryList)
    }
    $parts = @()
    foreach ($pair in @(@('bootloader', '0x0'), @('partitions', $partitionTableOffset), @('boot_app0', ('0x{0:x}' -f $regions.otadata.Offset)), @('app', $appStart))) {
        $file = Join-Path $folder ($pair[0] + '.bin')
        if ($pair[0] -ceq 'partitions') {
            [IO.File]::WriteAllBytes($file, $PartitionBytes)
        } else {
            [IO.File]::WriteAllBytes($file, [Text.Encoding]::ASCII.GetBytes($pair[0] + ' synthetic test bytes'))
        }
        $parts += @{ name = $pair[0]; offset = $pair[1]; file = $pair[0] + '.bin'; sha256 = (Get-FileHash $file).Hash }
    }
    return [pscustomobject]@{
        schema = 1; chip = 'esp32s3'; kind = 'enroll'; version = $Version; commit = '0' * 40
        fqbn = 'esp32:esp32:esp32s3:CDCOnBoot=cdc,USBMode=hwcdc,FlashSize=8M,PSRAM=enabled'
        flash_mode = 'dio'; flash_freq = '80m'; flash_size = '8MB'; app_offset = $appStart; parts = $parts
    }
}
function Save-Fixture($Manifest) {
    $Manifest | ConvertTo-Json -Depth 10 | Set-Content -LiteralPath (Join-Path $folder 'manifest.json') -Encoding ASCII
}
try {
    foreach ($target in @('alias', 'alias-1.example', '_alias', 'user@host', 'user.name-1@127.0.0.1')) {
        Assert-Equal (Test-FlashServer $target) $true
    }
    foreach ($target in @('', '-alias', '-user@host', 'user@-host', 'user@@host', '@host', 'user@',
        ' alias', 'alias ', "alias`n", "alias`r", "alias`t", 'user host', 'host:22', '[::1]',
        'alias/path', 'alias\path', '$(id)', '`id`', 'alias;id', 'alias&', 'alias|id',
        'alias*', 'alias?', 'alias"', "alias'", 'alias%value', 'alias=value')) {
        Assert-Equal (Test-FlashServer $target) $false
    }
    Assert-Equal (Get-FlashLabel ('@' + 'RELEASE_TAG' + '@')) 'development checkout'
    Assert-Equal (Get-FlashLabel 'v0.00-test') 'release v0.00-test'
    $savedSystemRoot = $env:SystemRoot
    try {
        $env:SystemRoot = $folder
        Assert-Equal (Get-FlashScp) 'scp'
        $openSsh = Join-Path $folder 'System32\OpenSSH'
        [IO.Directory]::CreateDirectory($openSsh) | Out-Null
        $nativeScp = Join-Path $openSsh 'scp.exe'
        [IO.File]::WriteAllText($nativeScp, '')
        Assert-Equal (Get-FlashScp) $nativeScp
    } finally { $env:SystemRoot = $savedSystemRoot }
    $m = New-Fixture
    Save-Fixture $m
    $validated = (Test-FlashManifest $folder $false).Manifest
    Assert-Equal $validated.kind 'enroll'
    Assert-Equal ((Get-FlashPart $validated $true).name -join ',') 'bootloader,partitions,boot_app0,app'
    Assert-Equal ((Get-FlashPart $validated $false).name -join ',') 'app'
    Assert-Rejected { Test-FlashManifest $folder $true }
    $m.kind = 'normal'; Save-Fixture $m
    Assert-Equal (Test-FlashManifest $folder $true).Manifest.kind 'normal'
    Assert-Equal ((Get-FlashPart $m $false).name -join ',') 'app'
    foreach ($change in @(@('schema', 2), @('schema', '1'), @('chip', 'esp32'), @('kind', 'other'),
        @('flash_size', '16MB'), @('flash_mode', 'bad'), @('flash_freq', 'bad'),
        @('commit', 'bad'), @('fqbn', 'other'), @('app_offset', '0x20000'))) {
        $m = New-Fixture; $m.($change[0]) = $change[1]; Save-Fixture $m
        Assert-Rejected { Test-FlashManifest $folder $false }
    }
    foreach ($change in @(@('file', '../app.bin'), @('sha256', ('0' * 64)), @('offset', $nvsStart),
        @('offset', '0x20000'), @('offset', $appEnd),
        @('offset', ('0x{0:x}' -f ($regions.factory.Offset + 1))), @('offset', '0x1;id'), @('name', 'bootloader'))) {
        $m = New-Fixture; $m.parts[3][$change[0]] = $change[1]
        if ($change[0] -ceq 'offset') { $m.app_offset = $change[1] }
        Save-Fixture $m
        Assert-Rejected { Test-FlashManifest $folder $false }
    }
    $m = New-Fixture; Save-Fixture $m
    [IO.File]::WriteAllBytes((Join-Path $folder 'app.bin'), [byte[]]@(1, 2, 3))
    Assert-Rejected { Test-FlashManifest $folder $false }
    Remove-Item (Join-Path $folder 'app.bin')
    Assert-Rejected { Test-FlashManifest $folder $false }
    $m = New-Fixture
    [IO.File]::WriteAllBytes((Join-Path $folder 'app.bin'), [byte[]]::new($regions.factory.Size + 1))
    $m.parts[3].sha256 = (Get-FileHash (Join-Path $folder 'app.bin')).Hash; Save-Fixture $m
    Assert-Rejected { Test-FlashManifest $folder $false }
    $m = New-Fixture; $m.parts[2].offset = $nvsStart; Save-Fixture $m
    Assert-Rejected { Test-FlashManifest $folder $false }
    $m = New-Fixture; $m.parts[0].offset = '0x1000'; Save-Fixture $m
    Assert-Rejected { Test-FlashManifest $folder $false }
    $m = New-Fixture; $m.parts[2].offset = '0xf000'; Save-Fixture $m
    Assert-Rejected { Test-FlashManifest $folder $false }
    Assert-Equal (Select-FlashPort 'COMx' @() '') 'COMx'
    Assert-Equal (Select-FlashPort '' @('COMx') '') 'COMx'
    Assert-Equal (Select-FlashPort '' @('COMx', 'COMy') '2') 'COMy'
    Assert-Rejected { Select-FlashPort '' @() '' }
    Assert-Rejected { Select-FlashPort '' @('COMx', 'COMy') '0' }
    Assert-Rejected { Select-FlashPort '' @('COMx', 'COMy') '3' }
    Assert-Rejected { Select-FlashPort '' @('COMx', 'COMy') 'other' }

    $partFile = Join-Path $folder 'check-partitions.bin'
    $largeEntries = New-StandardPartitionEntryList
    $largeBytes = New-PartitionTable -Entries $largeEntries
    [IO.File]::WriteAllBytes($partFile, $largeBytes)
    Assert-Equal (Get-FileHash -LiteralPath $partFile).Hash.ToLowerInvariant() '8effc4be2f5b7b8981d4b62137800e4d321da038900b87075081d312be150c60'
    Assert-Equal (Get-FlashPartitionLayout $partFile) 'large'
    $oldBytes = New-PartitionTable -Entries (New-StandardPartitionEntryList -SpiffsSize 0x260000 -CoredumpOffset 0x3F0000)
    [IO.File]::WriteAllBytes($partFile, $oldBytes)
    Assert-Equal (Get-FileHash -LiteralPath $partFile).Hash.ToLowerInvariant() 'a9e85a7e4463bc8ab28ff471688dbeb8a39da89c934b0b0a4a81b1db5a9cd5a6'
    Assert-Equal (Get-FlashPartitionLayout $partFile) 'old'

    # Valid binary records with unsupported partition definitions.
    $unrecognised = [ordered]@{
        'No factory' = (New-PartitionTable -Entries ($largeEntries[0,1,3,4]))
        'Order changed' = (New-PartitionTable -Entries ($largeEntries[1,0,2,3,4]))
    }
    foreach ($variant in @(
        @{ Name = 'Overlap'; Index = 2; Field = 'Size'; Value = 0x190000 },
        @{ Name = 'Read-only spiffs'; Index = 3; Field = 'Flags'; Value = 2 },
        @{ Name = 'Encrypted spiffs'; Index = 3; Field = 'Flags'; Value = 1 },
        @{ Name = 'NVS subtype'; Index = 3; Field = 'Subtype'; Value = 2 },
        @{ Name = 'Past 8 MiB'; Index = 3; Field = 'Size'; Value = 0x6D0000 }
    )) {
        $entries = New-StandardPartitionEntryList
        $entries[$variant.Index][$variant.Field] = $variant.Value
        if ($variant.Name -eq 'Past 8 MiB') { $entries[4].Offset = 0x860000 }
        $unrecognised[$variant.Name] = New-PartitionTable -Entries $entries
    }
    foreach ($case in $unrecognised.GetEnumerator()) {
        [IO.File]::WriteAllBytes($partFile, $case.Value)
        Assert-Equal (Get-FlashPartitionLayout $partFile) 'unrecognised'
    }

    $badMd5 = [byte[]]$largeBytes.Clone(); $badMd5[176] = $badMd5[176] -bxor 1
    $badMd5Hdr = [byte[]]$largeBytes.Clone(); $badMd5Hdr[162] = 0
    $badTail = [byte[]]$largeBytes.Clone(); $badTail[192] = 0
    $badPadding = [byte[]]$largeBytes.Clone(); $badPadding[0xBFF] = 0
    $badMagic = [byte[]]$largeBytes.Clone(); $badMagic[0] = 0
    $manyEntries = @(0..96 | ForEach-Object {
        @{ Name = "p$_"; Type = 1; Subtype = 0x40; Offset = 0x9000 + ($_ * 0x1000); Size = 0x1000 }
    })
    $malformed = [ordered]@{
        'No MD5' = (New-PartitionTable -Entries $largeEntries -IncludeMd5 $false)
        '192 bytes through MD5' = [byte[]]$largeBytes[0..191]
        'Entries past 0xc00' = (New-PartitionTable -Entries $manyEntries -PadTo 0x1000)
        'No room for end record' = (New-PartitionTable -Entries $manyEntries[0..94])
        'Wrong file size' = [byte[]]($largeBytes + 0xFF)
        'MD5 mismatch' = $badMd5
        'Bad MD5 header' = $badMd5Hdr
        'Bad end record' = $badTail
        'Bad padding' = $badPadding
        'Bad entry magic' = $badMagic
        'Empty' = [byte[]]::new(0)
        'Zero size entry' = (New-PartitionTable -Entries (New-StandardPartitionEntryList -SpiffsSize 0))
    }
    foreach ($case in $malformed.GetEnumerator()) {
        [IO.File]::WriteAllBytes($partFile, $case.Value)
        Assert-Rejected { Get-FlashPartitionLayout $partFile }
        $m = New-Fixture -PartitionBytes $case.Value; Save-Fixture $m
        Assert-Rejected { Test-FlashManifest $folder $false }
    }
    Remove-Item -LiteralPath $partFile -Force
    $m = New-Fixture -Version ''; Save-Fixture $m
    Assert-Rejected { Test-FlashManifest $folder $false }

    # Load the real backup reader's AST, mock only esptool. A simulated USB
    # failure at one 4 KB block must recover via 2 KB halves in byte order.
    $tokens = $null; $parseErrors = $null
    $ast = [Management.Automation.Language.Parser]::ParseInput($source, [ref]$tokens, [ref]$parseErrors)
    Assert-Equal $parseErrors.Count 0
    $reader = $ast.Find({ param($node) $node -is [Management.Automation.Language.FunctionDefinitionAst] -and $node.Name -eq 'Read-FactoryRange' }, $true)
    . ([scriptblock]::Create($reader.Extent.Text))
    $temp = $folder; $common = @(); $readCommand = 'read-flash'
    $Esptool = Join-Path $folder 'fake-esptool.ps1'
    @'
param($Command, $Offset, $Length, $Destination)
$offsetNumber = [Convert]::ToInt32($Offset.Substring(2), 16)
$lengthNumber = [Convert]::ToInt32($Length.Substring(2), 16)
if ($lengthNumber -gt 2048 -and $offsetNumber -le 4096 -and ($offsetNumber + $lengthNumber) -gt 4096) {
    $global:LASTEXITCODE = 1; return
}
$bytes = [byte[]]::new($lengthNumber)
for ($index = 0; $index -lt $lengthNumber; $index++) { $bytes[$index] = [byte](($offsetNumber + $index) % 251) }
[IO.File]::WriteAllBytes($Destination, $bytes)
$global:LASTEXITCODE = 0
'@ | Set-Content -LiteralPath $Esptool -Encoding ASCII
    $backup = Join-Path $folder 'backup.bin'
    Read-FactoryRange 0 16384 $backup
    $actual = [IO.File]::ReadAllBytes($backup)
    Assert-Equal $actual.Length 16384
    for ($i = 0; $i -lt $actual.Length; $i++) {
        if ($actual[$i] -ne ($i % 251)) { throw 'Backup concatenation changed byte order.' }
    }
    $script:checks++
    # End-to-end DryRun must call only esptool's version query, never a device
    # command, and must remove its private firmware copy on success and error.
    if ($env:OS -eq 'Windows_NT') {
        @'
param($Command)
if ($Command -ne 'version') { throw 'A dry run tried to access a device.' }
Write-Output 'esptool v5.6.0'
$global:LASTEXITCODE = 0
'@ | Set-Content -LiteralPath $Esptool -Encoding ASCII
        $savedTemp = $env:TEMP
        $env:TEMP = $folder
        try {
            foreach ($mode in @('first', 'update', 'cleanup')) {
                $m = New-Fixture
                if ($mode -eq 'cleanup') { $m.kind = 'normal' }
                Save-Fixture $m
                $options = @{ Path = $folder; Port = 'COMx'; DryRun = $true; Esptool = $Esptool }
                if ($mode -eq 'first') { $options.FirstInstall = $true; $options.BackupDir = Join-Path $folder 'backups' }
                if ($mode -eq 'cleanup') { $options.Cleanup = $true }
                $transcript = (& $scriptPath @options 6>&1 | Out-String -Width 32767)
                $writeLine = ($transcript -split '\r?\n' | Where-Object { $_ -match 'write-flash' })
                $expectedCount = 1; if ($mode -eq 'first') { $expectedCount = 4 }
                Assert-Equal ([regex]::Matches($writeLine, '\.bin').Count) $expectedCount
                Assert-Equal ($transcript -match '--erase-all') $false
                $commands = @($transcript -split '\r?\n' | Where-Object { $_ -match '^DRY RUN:.*--chip' })
                Assert-Equal ($transcript.Contains('Tracker flash (development checkout).')) $true
                Assert-Equal ($transcript.Contains('Firmware bundle to install: v0.08+0123456789')) $true
                Assert-Equal ($transcript.Contains('Bundle internal trip store (spiffs): larger store (6.375 MiB')) $true
                Assert-Equal ($commands[0] -match "'--before' '$(if ($mode -eq 'first') { 'no-reset' } else { 'default-reset' })'") $true
                Assert-Equal ($writeLine -match "'--before' 'no-reset' '--after' 'hard-reset'") $true
                Assert-Equal (@($commands | Where-Object { $_ -match 'erase-flash' }).Count) $(if ($mode -eq 'first') { 1 } else { 0 })
                if ($mode -eq 'first') {
                    Assert-Equal ($commands[-2] -match 'erase-flash') $true
                    Assert-Equal ($commands[-3] -match 'read-flash') $true
                    Assert-Equal ($commands[-3] -match 'supreme-flash-') $true
                    Assert-Equal ($transcript.Contains('Backing up the board''s 8 MB flash twice. On Windows some reads print "No more data to read from the serial port"; the script retries those in smaller pieces. That''s expected.')) $true
                    Assert-Equal ($transcript.Contains('an intentional full re-provision')) $true
                    Assert-Equal ($transcript.Contains('Never for a routine update')) $true
                    Assert-Equal ($transcript.Contains('wrong for a tracker already running this project')) $false
                    Assert-Equal ($transcript.Contains('First-install layout: this bundle gives the larger 6.375 MiB internal store')) $true
                    Assert-Equal ($transcript.Contains('small 2.375 MiB store')) $false
                    Assert-Equal ($transcript.Contains('LittleFS partition is fully erased; provisioning trip storage.')) $true
                    Assert-Equal ($transcript.Contains('Setup complete. Logging trips.')) $true
                } else {
                    Assert-Equal ($transcript.Contains('No more data to read from the serial port')) $false
                }
                Assert-Equal (@(Get-ChildItem $folder -Directory -Filter 'tracker-flash-*').Count) 0
            }
            $m = New-Fixture; $m.kind = 'normal'; Save-Fixture $m
            $helpText = (& $scriptPath -Help 6>&1 | Out-String -Width 32767)
            Assert-Equal ($helpText.Contains('an intentional full re-provision')) $true
            Assert-Equal ($helpText.Contains('Never for a routine update.')) $true
            Assert-Equal ($helpText.Contains('Use only for a new/factory board.')) $false
            # Apply the release builder's global byte replacement to the whole
            # script: the comparison must still identify a stamped release.
            $releaseScript = Join-Path $folder 'release-flash.ps1'
            [IO.File]::WriteAllText($releaseScript, $source.Replace(('@' + 'RELEASE_TAG' + '@'), 'v0.00-test'))
            $transcript = (& $releaseScript @options 6>&1 | Out-String -Width 32767)
            Assert-Equal ($transcript.Contains('Tracker flash (release v0.00-test).')) $true
            # Exercise the real SSH-copy branch with a function test double.
            # No executable scp/ssh is allowed to run in these tests.
            function scp {
                Assert-Equal $args[0] '-rq'
                $expectedRemote = 'alias:~/mileage-tracker/firmware-out/current/'
                if ($env:FLASH_TEST_UNRAID -eq '1') { $expectedRemote = 'root@host.invalid:/mnt/pool/appdata/mileage-tracker/firmware-out/current/' }
                Assert-Equal $args[1] $expectedRemote
                $destination = $args[2]
                if ($env:FLASH_TEST_COPY_FAILURE -eq '1') { Write-Error 'Synthetic Connection closed'; $global:LASTEXITCODE = 1; return }
                [IO.Directory]::CreateDirectory($destination) | Out-Null
                foreach ($file in @('manifest.json', 'bootloader.bin', 'partitions.bin', 'boot_app0.bin', 'app.bin')) {
                    [IO.File]::Copy((Join-Path $folder $file), (Join-Path $destination $file))
                }
                $global:LASTEXITCODE = 0
            }
            $scpResolver = $ast.Find({ param($node) $node -is [Management.Automation.Language.FunctionDefinitionAst] -and $node.Name -eq 'Get-FlashScp' }, $true)
            $copyScript = Join-Path $folder 'copy-flash.ps1'
            [IO.File]::WriteAllText($copyScript, $source.Replace($scpResolver.Extent.Text, "function Get-FlashScp { return 'scp' }"))
            try {
                $null = & $copyScript -Server alias -Port COMx -Esptool $Esptool -DryRun 6>&1
                $env:FLASH_TEST_UNRAID = '1'
                $null = & $copyScript -Server root@host.invalid -InstallDir /mnt/pool/appdata/mileage-tracker -Port COMx -Esptool $Esptool -DryRun 6>&1
                Remove-Item Env:\FLASH_TEST_UNRAID
                $env:FLASH_TEST_COPY_FAILURE = '1'
                $copyError = ''
                try { $null = & $copyScript -Server alias -Port COMx -Esptool $Esptool -DryRun 6>&1 2>&1 } catch { $copyError = $_.Exception.Message }
                Assert-Equal ($copyError.Contains('Firmware copy failed.')) $true
                Assert-Equal ($copyError.Contains('Git Bash')) $true
                Assert-Equal (@(Get-ChildItem $folder -Directory -Filter 'tracker-flash-*').Count) 0
            } finally {
                Remove-Item Function:\scp
                Remove-Item Env:\FLASH_TEST_COPY_FAILURE -ErrorAction SilentlyContinue
                Remove-Item Env:\FLASH_TEST_UNRAID -ErrorAction SilentlyContinue
            }
            # Run the entire real flow with fake esptool and queued Read-Host
            # answers. Actual erase/write commands can only reach this fake.
            @'
$toolArgs = @($args)
@{ Arguments = [string[]]$toolArgs } | ConvertTo-Json -Compress | Add-Content -LiteralPath $env:FLASH_TEST_LOG
$global:LASTEXITCODE = 0
if (($toolArgs -join ',') -eq 'version') { Write-Output ('esptool v' + $env:FLASH_TEST_MAJOR + '.6.0'); return }
if ('chip-id' -in $toolArgs -or 'chip_id' -in $toolArgs) {
    if ($env:FLASH_TEST_FAILURE -eq 'stderr') { Write-Error 'Synthetic diagnostic with a successful exit' }
    if ($env:FLASH_TEST_FAILURE -eq 'chip' -or
        ($env:FLASH_TEST_FAILURE -eq 'auto' -and ('default-reset' -in $toolArgs -or 'default_reset' -in $toolArgs))) {
        Write-Error 'Synthetic connection failure on stderr'
        $global:LASTEXITCODE = 1; return
    }
}
if (('write-flash' -in $toolArgs -or 'write_flash' -in $toolArgs) -and $env:FLASH_TEST_FAILURE -eq 'write') {
    $global:LASTEXITCODE = 1; return
}
if ('read-flash' -in $toolArgs -or 'read_flash' -in $toolArgs) {
    if ($env:FLASH_TEST_FAILURE -eq 'read') { $global:LASTEXITCODE = 1; return }
    $stream = [IO.File]::Create($toolArgs[-1])
    try {
        $size = 8388608; if ($env:FLASH_TEST_FAILURE -eq 'short') { $size = 17 }
        $stream.SetLength($size)
        if ($env:FLASH_TEST_FAILURE -eq 'mismatch' -and $toolArgs[-1].EndsWith('.verify.bin')) { $stream.WriteByte(1) }
    } finally { $stream.Dispose() }
}
if (('erase-flash' -in $toolArgs -or 'erase_flash' -in $toolArgs) -and $env:FLASH_TEST_FAILURE -eq 'erase') { $global:LASTEXITCODE = 1 }
'@ | Set-Content -LiteralPath $Esptool -Encoding ASCII
            function Read-Host {
                [Diagnostics.CodeAnalysis.SuppressMessageAttribute('PSAvoidOverwritingBuiltInCmdlets', '', Justification = 'Test double for interactive prompts; removed in finally.')]
                param([string]$Prompt)
                Write-Host $Prompt
                $global:flashTestPromptCalls++
                if ($global:flashTestAnswers.Count -eq 0) { throw ('Unexpected prompt: ' + $Prompt) }
                return $global:flashTestAnswers.Dequeue()
            }
            function Invoke-WebRequest {
                [Diagnostics.CodeAnalysis.SuppressMessageAttribute('PSAvoidOverwritingBuiltInCmdlets', '', Justification = 'Test double for esptool download; removed in finally.')]
                param()
                $global:flashTestDownloadCalls++
                throw 'Unexpected esptool download'
            }
            function Invoke-MockedFlash($Options, [string[]]$Replies, [string]$Failure = '', [int]$Major = 5, [switch]$Acquire) {
                $global:flashTestPromptCalls = 0
                $global:flashTestDownloadCalls = 0
                $global:flashTestAnswers = New-Object 'Collections.Generic.Queue[string]'
                foreach ($reply in $Replies) { $global:flashTestAnswers.Enqueue($reply) }
                $env:FLASH_TEST_LOG = Join-Path $folder 'commands.txt'
                [IO.File]::WriteAllText($env:FLASH_TEST_LOG, '')
                $env:FLASH_TEST_FAILURE = $Failure; $env:FLASH_TEST_MAJOR = [string]$Major
                $settings = @{ Path = $folder; Port = 'COMx'; Esptool = $Esptool; BackupDir = (Join-Path $folder 'backups') }
                if ($Acquire) { $settings.Remove('Esptool') }
                foreach ($key in $Options.Keys) { $settings[$key] = $Options[$key] }
                $rejected = $false
                $transcript = ''; $errorMessage = ''
                try { $transcript = (& $scriptPath @settings 6>&1 2>&1 | Out-String -Width 32767) } catch { $rejected = $true; $errorMessage = $_.Exception.Message }
                $commands = @(Get-Content -LiteralPath $env:FLASH_TEST_LOG | ForEach-Object {
                    $_ | ConvertFrom-Json
                })
                Assert-Equal (@(Get-ChildItem $folder -Directory -Filter 'tracker-flash-*').Count) 0
                return [pscustomobject]@{ Rejected = $rejected; Commands = $commands; Transcript = $transcript; ErrorMessage = $errorMessage }
            }
            $m = New-Fixture; Save-Fixture $m
            foreach ($major in @(4, 5)) {
                $suffix = '-flash'; if ($major -eq 4) { $suffix = '_flash' }
                foreach ($scenario in @(
                    @{ Options = @{ FirstInstall = $true }; Replies = @('', 'ERASE'); Reads = 2 },
                    @{ Options = @{}; Replies = @('yes', '', 'ERASE'); Reads = 2 },
                    @{ Options = @{ FirstInstall = $true; SkipBackup = $true }; Replies = @('', 'ERASE'); Reads = 0 }
                )) {
                    $run = Invoke-MockedFlash $scenario.Options $scenario.Replies '' $major
                    Assert-Equal $run.Rejected $false
                    Assert-Equal ($run.Commands[-2].Arguments -contains ('erase' + $suffix)) $true
                    Assert-Equal ($run.Commands[-1].Arguments -contains ('write' + $suffix)) $true
                    Assert-Equal (@($run.Commands | Where-Object { $_.Arguments -contains ('read' + $suffix) }).Count) $scenario.Reads
                    Assert-Equal ($run.Transcript.Contains('Backing up the board''s 8 MB flash twice. On Windows some reads print "No more data to read from the serial port"; the script retries those in smaller pieces. That''s expected.')) ($scenario.Reads -gt 0)
                    Assert-Equal (@($run.Commands[-1].Arguments | Where-Object { $_ -match '\.bin$' }).Count) 4
                    Assert-Equal (@($run.Commands | Where-Object { 'default-reset' -in $_.Arguments -or 'default_reset' -in $_.Arguments }).Count) 0
                }
            }
            foreach ($skip in @($false, $true)) {
                foreach ($reply in @('yes', 'erase', 'ERASE ', '')) {
                    $run = Invoke-MockedFlash @{ FirstInstall = $true; SkipBackup = $skip } @('', $reply)
                    Assert-Equal $run.Rejected $true
                    Assert-Equal (@($run.Commands | Where-Object { 'erase-flash' -in $_.Arguments -or 'write-flash' -in $_.Arguments }).Count) 0
                    Assert-Equal $global:flashTestAnswers.Count 0
                }
            }
            foreach ($failure in @('read', 'short', 'mismatch')) {
                $run = Invoke-MockedFlash @{ FirstInstall = $true } @('', 'ERASE') $failure
                Assert-Equal $run.Rejected $true
                Assert-Equal (@($run.Commands | Where-Object { 'erase-flash' -in $_.Arguments -or 'write-flash' -in $_.Arguments }).Count) 0
                Assert-Equal $global:flashTestAnswers.Count 1
            }
            $run = Invoke-MockedFlash @{ FirstInstall = $true } @('', 'ERASE') 'erase'
            Assert-Equal $run.Rejected $true
            Assert-Equal (@($run.Commands | Where-Object { 'write-flash' -in $_.Arguments }).Count) 0
            $m.kind = 'normal'; Save-Fixture $m
            foreach ($major in @(4, 5)) {
                $auto = 'default-reset'; $noReset = 'no-reset'; $hardReset = 'hard-reset'; $chip = 'chip-id'; $write = 'write-flash'
                if ($major -eq 4) { $auto = 'default_reset'; $noReset = 'no_reset'; $hardReset = 'hard_reset'; $chip = 'chip_id'; $write = 'write_flash' }
                foreach ($cleanup in @($false, $true)) {
                    $replies = @(); if (-not $cleanup) { $replies = @('no') }
                    $modeOptions = @{}; if ($cleanup) { $modeOptions.Cleanup = $true }
                    $run = Invoke-MockedFlash $modeOptions $replies '' $major
                    Assert-Equal $run.Rejected $false
                    Assert-Equal $run.Commands.Count 3
                    Assert-Equal ($run.Commands[1].Arguments -contains $auto) $true
                    Assert-Equal ($run.Transcript -match 'Download mode: hold BOOT') $false
                    Assert-Equal ($run.Commands[-1].Arguments -contains $noReset) $true
                    Assert-Equal ($run.Commands[-1].Arguments -contains $hardReset) $true
                    Assert-Equal (@($run.Commands[-1].Arguments | Where-Object { $_ -match '\.bin$' }).Count) 1
                    Assert-Equal $global:flashTestAnswers.Count 0
                    foreach ($failure in @('auto', 'chip')) {
                        $run = Invoke-MockedFlash $modeOptions ($replies + @('', 'COMy')) $failure $major
                        Assert-Equal $run.Rejected ($failure -eq 'chip')
                        Assert-Equal ($run.Commands[1].Arguments -contains $auto) $true
                        Assert-Equal ($run.Commands[2].Arguments -contains $chip) $true
                        Assert-Equal ($run.Commands[2].Arguments -contains $noReset) $true
                        Assert-Equal ($run.Commands[2].Arguments -contains 'COMy') $true
                        Assert-Equal (@($run.Commands | Where-Object { $write -in $_.Arguments }).Count) $(if ($failure -eq 'chip') { 0 } else { 1 })
                        if ($failure -eq 'auto') {
                            Assert-Equal ($run.Commands[-1].Arguments -contains 'COMy') $true
                            Assert-Equal (@($run.Commands[-1].Arguments | Where-Object { $_ -match '\.bin$' }).Count) 1
                        }
                        Assert-Equal $global:flashTestAnswers.Count 0
                    }
                    $run = Invoke-MockedFlash $modeOptions $replies 'write' $major
                    Assert-Equal $run.Rejected $true
                    Assert-Equal $run.Commands.Count 3
                    Assert-Equal $global:flashTestAnswers.Count 0
                    $run = Invoke-MockedFlash $modeOptions $replies 'stderr' $major
                    Assert-Equal $run.Rejected $false
                    Assert-Equal $run.Commands.Count 3
                    Assert-Equal $global:flashTestAnswers.Count 0
                }
            }
            foreach ($invalid in @(@{ SkipBackup = $true }, @{ Cleanup = $true; FirstInstall = $true })) {
                $run = Invoke-MockedFlash $invalid @('')
                Assert-Equal $run.Rejected $true
                Assert-Equal $run.Commands.Count 0
            }
            # Check the actual questions in the same transcript as the status lines.
            $m = New-Fixture -PartitionBytes $oldBytes -Version 'v1.10+abcdef1234'; Save-Fixture $m
            $run = Invoke-MockedFlash @{} @('yes', '', 'ERASE')
            Assert-Equal $run.Rejected $false
            $previous = -1
            foreach ($marker in @('Firmware bundle to install: v1.10+abcdef1234',
                'old smaller store (2.375 MiB', 'First install (new board, or full re-provision;',
                'Backing up the board''s 8 MB flash twice. On Windows some reads print "No more data to read from the serial port"; the script retries those in smaller pieces. That''s expected.',
                'After the erase, the board will have the small 2.375 MiB store', 'Type ERASE to erase the whole internal flash')) {
                $index = $run.Transcript.IndexOf($marker)
                Assert-Equal ($index -gt $previous) $true
                $previous = $index
            }
            Assert-Equal ($run.Commands[-2].Arguments -contains 'erase-flash') $true
            Assert-Equal ($run.Commands[-1].Arguments -contains 'write-flash') $true

            foreach ($case in $malformed.GetEnumerator()) {
                $m = New-Fixture -PartitionBytes $case.Value
                $m.kind = 'normal'; Save-Fixture $m
                foreach ($mode in @(@{ FirstInstall = $true }, @{}, @{ Cleanup = $true })) {
                    $run = Invoke-MockedFlash $mode @('yes', '', 'ERASE') -Acquire
                    Assert-Equal $run.Rejected $true
                    Assert-Equal $run.ErrorMessage 'Invalid firmware manifest, partition table, unsafe offsets, kind, size or checksum.'
                    Assert-Equal $run.Commands.Count 0
                    Assert-Equal $global:flashTestDownloadCalls 0
                    Assert-Equal $global:flashTestPromptCalls 0
                }
            }
            foreach ($case in $unrecognised.GetEnumerator()) {
                $m = New-Fixture -PartitionBytes $case.Value
                $m.kind = 'normal'; Save-Fixture $m
                $run = Invoke-MockedFlash @{ FirstInstall = $true } @('', 'ERASE') -Acquire
                Assert-Equal $run.Rejected $true
                Assert-Equal $run.ErrorMessage 'First install refused: the partition table is not one this helper ships. Rebuild the bundle from a supported release.'
                Assert-Equal $run.Commands.Count 0
                Assert-Equal $global:flashTestDownloadCalls 0
                Assert-Equal $global:flashTestPromptCalls 0
                foreach ($mode in @(@{}, @{ Cleanup = $true })) {
                    $run = Invoke-MockedFlash $mode @()
                    Assert-Equal $run.Rejected $false
                    Assert-Equal ($run.Transcript.Contains("WARNING: Bundle partition layout is unrecognised. This run will update only the app and keep the board's current partition layout.")) $true
                    Assert-Equal $run.Commands.Count 3
                    Assert-Equal ($run.Commands[-1].Arguments -contains 'write-flash') $true
                    $images = $run.Commands[-1].Arguments | Where-Object { $_ -match '\.bin$' }
                    Assert-Equal ([IO.Path]::GetFileName(($images -join ','))) 'app.bin'
                    Assert-Equal (@($images).Count) 1
                    Assert-Equal $global:flashTestPromptCalls 0
                }
            }
            $m = New-Fixture; Save-Fixture $m
            [IO.File]::WriteAllBytes((Join-Path $folder 'app.bin'), [byte[]]@(1, 2, 3))
            Assert-Rejected { & $scriptPath @options }
            Assert-Equal (@(Get-ChildItem $folder -Directory -Filter 'tracker-flash-*').Count) 0
        } finally {
            $env:TEMP = $savedTemp
            Remove-Item Function:\Read-Host, Function:\Invoke-WebRequest -ErrorAction SilentlyContinue
            Remove-Variable flashTestAnswers, flashTestPromptCalls, flashTestDownloadCalls -Scope Global -ErrorAction SilentlyContinue
            Remove-Item Env:\FLASH_TEST_LOG, Env:\FLASH_TEST_FAILURE, Env:\FLASH_TEST_MAJOR -ErrorAction SilentlyContinue
        }
    }
    Write-Output "PASS: $script:checks PowerShell flash safety checks (no device)."
} finally {
    Remove-Item -LiteralPath $folder -Recurse -Force
}
