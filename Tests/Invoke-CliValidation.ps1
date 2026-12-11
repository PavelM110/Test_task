# Windows PowerShell 5.1 / PowerShell 7.
# Tests the current CLI's validation paths before any device is opened.
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string]$ExePath,
    [string]$OutputDirectory = (Join-Path $PWD 'cli-test-results'),
    [ValidateRange(1, 120)]
    [int]$TimeoutSeconds = 15
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

function ConvertTo-NativeArgument {
    param([AllowEmptyString()][string]$Value)
    $escaped = [regex]::Replace($Value, '(\\*)"', '$1$1\"')
    $escaped = [regex]::Replace($escaped, '(\\+)$', '$1$1')
    return '"' + $escaped + '"'
}

function Invoke-ValidationCase {
    param($Case, [string]$ProgramPath, [string]$WorkingDirectory)
    $argumentLine = ($Case.Arguments | ForEach-Object {
        ConvertTo-NativeArgument ([string]$_)
    }) -join ' '
    $info = New-Object System.Diagnostics.ProcessStartInfo
    $info.FileName = $ProgramPath
    $info.Arguments = $argumentLine
    $info.WorkingDirectory = $WorkingDirectory
    $info.UseShellExecute = $false
    $info.CreateNoWindow = $true
    $info.RedirectStandardOutput = $true
    $info.RedirectStandardError = $true
    $process = New-Object System.Diagnostics.Process
    $process.StartInfo = $info
    $watch = [Diagnostics.Stopwatch]::StartNew()
    try {
        [void]$process.Start()
        $stdoutTask = $process.StandardOutput.ReadToEndAsync()
        $stderrTask = $process.StandardError.ReadToEndAsync()
        $timedOut = -not $process.WaitForExit($TimeoutSeconds * 1000)
        if ($timedOut) { $process.Kill() }
        $process.WaitForExit()
        $stdout = $stdoutTask.Result
        $stderr = $stderrTask.Result
        $exitCode = $process.ExitCode
        $output = $stdout + $stderr
        $passed = (-not $timedOut) -and ($exitCode -eq $Case.ExpectedExitCode) -and
                  ($output -match $Case.ExpectedPattern)
        [pscustomobject]@{
            Id = $Case.Id
            Name = $Case.Name
            Arguments = @($Case.Arguments)
            ExpectedExitCode = $Case.ExpectedExitCode
            ExitCode = $exitCode
            ExpectedPattern = $Case.ExpectedPattern
            Passed = $passed
            TimedOut = $timedOut
            DurationMs = $watch.ElapsedMilliseconds
            Stdout = $stdout
            Stderr = $stderr
        }
    }
    finally {
        $watch.Stop()
        $process.Dispose()
    }
}

$program = (Resolve-Path -LiteralPath $ExePath).ProviderPath
if (-not (Test-Path -LiteralPath $program -PathType Leaf)) {
    throw "Executable file not found: $program"
}
[void][IO.Directory]::CreateDirectory($OutputDirectory)
$outputRoot = (Resolve-Path -LiteralPath $OutputDirectory).ProviderPath
$runDirectory = Join-Path $outputRoot ('run-' + [DateTime]::UtcNow.ToString('yyyyMMddTHHmmssfffZ') + '-' + [Guid]::NewGuid().ToString('N').Substring(0,8))
[void][IO.Directory]::CreateDirectory($runDirectory)
$emptyFile = Join-Path $runDirectory 'empty input.bin'
$stream = [IO.File]::Open($emptyFile, [IO.FileMode]::CreateNew)
$stream.Dispose()
$missingFile = Join-Path $runDirectory 'missing input.bin'

# Every non-help case is rejected by the supplied source before open_device().
# Keep these cases invalid; do not insert valid hardware requests here.
$cases = @(
    @{Id='CLI01'; Name='No arguments'; Arguments=@(); ExpectedExitCode=0; ExpectedPattern='hwinfo-cli'},
    @{Id='CLI02'; Name='Help'; Arguments=@('help'); ExpectedExitCode=0; ExpectedPattern='mem-write'},
    @{Id='CLI03'; Name='Unknown command'; Arguments=@('unknown-command'); ExpectedExitCode=2; ExpectedPattern='Unknown command'},
    @{Id='CLI04'; Name='Missing argument'; Arguments=@('msr-read'); ExpectedExitCode=2; ExpectedPattern='Usage:'},
    @{Id='CLI05'; Name='Negative index'; Arguments=@('msr-read','-1'); ExpectedExitCode=2; ExpectedPattern='Invalid MSR index'},
    @{Id='CLI06'; Name='Index exceeds DWORD'; Arguments=@('msr-read','4294967296'); ExpectedExitCode=2; ExpectedPattern='Invalid MSR index'},
    @{Id='CLI07'; Name='Address exceeds uint64'; Arguments=@('mem-read','18446744073709551616','4'); ExpectedExitCode=2; ExpectedPattern='Invalid address or size'},
    @{Id='CLI08'; Name='Zero address'; Arguments=@('mem-read','0','4'); ExpectedExitCode=2; ExpectedPattern='Cannot read this address'},
    @{Id='CLI09'; Name='Range end overflow'; Arguments=@('mem-read','18446744073709551615','4'); ExpectedExitCode=2; ExpectedPattern='Cannot read this address'},
    @{Id='CLI10'; Name='Zero size'; Arguments=@('mem-read','1','0'); ExpectedExitCode=2; ExpectedPattern='Size must be at least'},
    @{Id='CLI11'; Name='Size exceeds DWORD'; Arguments=@('mem-read','1','4294967296'); ExpectedExitCode=2; ExpectedPattern='Invalid address or size'},
    @{Id='CLI12'; Name='Port exceeds uint16'; Arguments=@('port-read','65536','1'); ExpectedExitCode=2; ExpectedPattern='Port must be'},
    @{Id='CLI13'; Name='Unsupported byte size'; Arguments=@('port-read','1','7'); ExpectedExitCode=2; ExpectedPattern='size must be 1, 2 or 4 bytes'},
    @{Id='CLI14'; Name='Value exceeds 1 byte'; Arguments=@('port-write','1','1','256'); ExpectedExitCode=2; ExpectedPattern='Value does not fit the selected byte size'},
    @{Id='CLI15'; Name='Value exceeds 2 bytes'; Arguments=@('port-write','1','2','65536'); ExpectedExitCode=2; ExpectedPattern='Value does not fit the selected byte size'},
    @{Id='CLI16'; Name='MSR value exceeds uint64'; Arguments=@('msr-write','1','18446744073709551616'); ExpectedExitCode=2; ExpectedPattern='Invalid index or value'},
    @{Id='CLI17'; Name='Removed fixed-size read command'; Arguments=@('mem-read-32','0'); ExpectedExitCode=2; ExpectedPattern='Unknown command'},
    @{Id='CLI18'; Name='Removed fixed-size write command'; Arguments=@('mem-write-32','0','0'); ExpectedExitCode=2; ExpectedPattern='Unknown command'},
    @{Id='CLI19'; Name='Legacy 8-bit size rejected'; Arguments=@('port-read','1','8'); ExpectedExitCode=2; ExpectedPattern='size must be 1, 2 or 4 bytes'},
    @{Id='CLI20'; Name='Legacy 16-bit size rejected'; Arguments=@('port-write','1','16','0'); ExpectedExitCode=2; ExpectedPattern='size must be 1, 2 or 4 bytes'},
    @{Id='CLI21'; Name='Legacy 32-bit size rejected'; Arguments=@('port-read','1','32'); ExpectedExitCode=2; ExpectedPattern='size must be 1, 2 or 4 bytes'},
    @{Id='FILE01'; Name='Missing input file'; Arguments=@('mem-write','1',$missingFile); ExpectedExitCode=1; ExpectedPattern='Cannot open input file'},
    @{Id='FILE02'; Name='Empty input file'; Arguments=@('mem-write','1',$emptyFile); ExpectedExitCode=1; ExpectedPattern='Invalid file size'}
)

$osMetadataError = ''
try {
    $os = Get-CimInstance Win32_OperatingSystem
}
catch {
    $osMetadataError = $_.Exception.Message
    $os = [pscustomobject]@{
        Caption = 'Windows (CIM metadata unavailable)'
        Version = [Environment]::OSVersion.Version.ToString()
        BuildNumber = [Environment]::OSVersion.Version.Build
    }
}
$identity = [pscustomobject]@{
    StartedAtUtc = [DateTime]::UtcNow.ToString('o')
    ComputerName = $env:COMPUTERNAME
    OS = $os.Caption
    Version = $os.Version
    Build = $os.BuildNumber
    OSMetadataError = $osMetadataError
    PowerShell = $PSVersionTable.PSVersion.ToString()
    Executable = $program
    SHA256 = (Get-FileHash -LiteralPath $program -Algorithm SHA256).Hash
    Scope = 'CLI and file validation only; no service changes or hardware operations'
}
$results = @()
foreach ($case in $cases) {
    $result = Invoke-ValidationCase $case $program $runDirectory
    $results += $result
    $label = if ($result.Passed) { 'PASS' } else { 'FAIL' }
    Write-Host ('{0} {1}: {2} (exit {3}, expected {4})' -f
        $label, $result.Id, $result.Name, $result.ExitCode, $result.ExpectedExitCode)
}
$failed = @($results | Where-Object { -not $_.Passed }).Count
$report = [pscustomobject]@{
    Environment = $identity
    FinishedAtUtc = [DateTime]::UtcNow.ToString('o')
    Total = $results.Count
    Passed = $results.Count - $failed
    Failed = $failed
    Results = $results
}
$report | ConvertTo-Json -Depth 8 |
    Set-Content -LiteralPath (Join-Path $runDirectory 'results.json') -Encoding UTF8
$results | Select-Object Id,Name,ExpectedExitCode,ExitCode,Passed,TimedOut,DurationMs |
    Export-Csv -LiteralPath (Join-Path $runDirectory 'results.csv') -NoTypeInformation -Encoding UTF8
$lines = @(
    'HWINFO CLI validation'
    ($identity | Format-List | Out-String)
    ('Total: {0}; Passed: {1}; Failed: {2}' -f $report.Total,$report.Passed,$report.Failed)
)
foreach ($result in $results) {
    $lines += ''
    $lines += ('{0}: {1}' -f $result.Id,$result.Name)
    $lines += ('Arguments: ' + ($result.Arguments -join ' '))
    $lines += ('Exit: {0}; Expected: {1}; Passed: {2}; Timeout: {3}' -f
        $result.ExitCode,$result.ExpectedExitCode,$result.Passed,$result.TimedOut)
    $lines += $result.Stdout
    $lines += $result.Stderr
}
$lines | Set-Content -LiteralPath (Join-Path $runDirectory 'results.txt') -Encoding UTF8
Write-Host ('Results: ' + $runDirectory)
if ($failed -gt 0) { exit 1 }
exit 0
