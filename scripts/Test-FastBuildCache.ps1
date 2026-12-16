<#
.SYNOPSIS
Build and run a two-source program to test MSVC object cache reuse and invalidation.
.EXAMPLE
.\scripts\Test-FastBuildCache.ps1 -CMakeExecutable C:\Tools\CMake\bin\cmake.exe -FBuildExecutable C:\Tools\FASTBuild\FBuild.exe
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$CMakeExecutable,
    [Parameter(Mandatory)][string]$FBuildExecutable
)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
Import-Module (Join-Path $PSScriptRoot 'BuildSupport.psm1') -Force
. (Join-Path $PSScriptRoot 'FastBuild.ps1')

$testRoot = Join-Path (Split-Path -Parent $PSScriptRoot) ('artifacts/fastbuild-cache-tests/' + [Guid]::NewGuid().ToString('N'))
$fixtureSource = Join-Path $testRoot 'fixture source'
$fixtureBuild = Join-Path $testRoot 'build'
$fixtureCache = Join-Path $testRoot 'cache'
$logDirectory = $null
[void][IO.Directory]::CreateDirectory($fixtureSource)
$header = Join-Path $fixtureSource 'value.h'
[IO.File]::WriteAllText((Join-Path $fixtureSource 'CMakeLists.txt'), @'
cmake_minimum_required(VERSION 4.2)
project(CacheFixture LANGUAGES CXX)
add_executable(RestArtEngine main.cpp value.cpp)
'@)
[IO.File]::WriteAllText((Join-Path $fixtureSource 'main.cpp'), @'
#include <cstdio>
int get_value();
int main() { std::printf("%d\n", get_value()); }
'@)
[IO.File]::WriteAllText((Join-Path $fixtureSource 'value.cpp'), @'
#include "value.h"
int get_value() { return FIXTURE_VALUE; }
'@)
[IO.File]::WriteAllText($header, "#define FIXTURE_VALUE 17`n")

function Invoke-Stage([string]$Name, [string]$Program, [string[]]$CommandArguments, [hashtable]$ChildEnvironment, [string]$WorkingDirectory = $fixtureSource) {
    $log = Join-Path $logDirectory "$Name.log"
    $parameters = @{ FilePath = $Program; Arguments = $CommandArguments; WorkingDirectory = $WorkingDirectory; LogPath = $log }
    if ($null -ne $ChildEnvironment) { $parameters.ChildEnvironment = $ChildEnvironment }
    $result = Invoke-BuildProcess @parameters
    if ($result.exitCode -ne 0) { throw "$Name failed with exit code $($result.exitCode). See $log" }
}

$settings = @{
    Root = $fixtureSource; BuildDirectory = $fixtureBuild; Configuration = 'Debug'; Target = 'Engine'
    Rebuild = $false; Jobs = 2; CMakeExecutable = (Resolve-Path -LiteralPath $CMakeExecutable).Path
    FBuildExecutable = (Resolve-Path -LiteralPath $FBuildExecutable).Path; CacheDirectory = $fixtureCache; Distributed = $false
}

function Invoke-CheckBuild([string]$Step) {
    $script:logDirectory = Join-Path $testRoot $Step
    [void][IO.Directory]::CreateDirectory($logDirectory)
    Invoke-RaFastBuild @settings -RunDirectory $logDirectory
}

function Assert-CacheCounts([int]$Hits, [int]$Misses, [int]$Stores) {
    $log = Join-Path $logDirectory 'build.log'
    $lines = [IO.File]::ReadAllText($log)
    foreach ($entry in @{ Hits = $Hits; Misses = $Misses; Stores = $Stores }.GetEnumerator()) {
        $pattern = '(?m)^\s*-\s*' + $entry.Key + '\s*:\s*(\d+)\b'
        $match = [regex]::Match($lines, $pattern)
        if (!$match.Success -or [int]$match.Groups[1].Value -ne $entry.Value) {
            throw "Expected $($entry.Key)=$($entry.Value). See $log"
        }
    }
}

function Find-FixtureOutput([string]$Pattern) {
    $items = @(Get-ChildItem -LiteralPath $fixtureBuild -Recurse -File | Where-Object { $_.Name -match $Pattern })
    if ($items.Count -ne 1) { throw "Expected one fixture output matching $Pattern under $fixtureBuild, found $($items.Count)." }
    $items[0].FullName
}

function Assert-ProgramValue([int]$Expected) {
    $executable = Find-FixtureOutput '^RestArtEngine\.exe$'
    $actual = & $executable
    if ($LASTEXITCODE -ne 0 -or "$actual" -cne "$Expected") { throw "Expected stdout '$Expected', got '$actual' (exit $LASTEXITCODE)." }
}

Write-Host "FASTBuild cache fixture: $testRoot"
Invoke-CheckBuild 'cold'
Assert-CacheCounts 0 2 2
Assert-ProgramValue 17
$mainObject = Find-FixtureOutput '^main\.cpp\.obj$'
$valueObject = Find-FixtureOutput '^value\.cpp\.obj$'
$executable = Find-FixtureOutput '^RestArtEngine\.exe$'
Remove-Item -LiteralPath $mainObject, $valueObject, $executable
Invoke-CheckBuild 'warm'
Assert-CacheCounts 2 0 0
Assert-ProgramValue 17

# Delete only the independent object. The dependent object still exists, so
# its recompilation must follow from the header change itself.
Remove-Item -LiteralPath $mainObject, $executable
[IO.File]::WriteAllText($header, "#define FIXTURE_VALUE 29`n")
Invoke-CheckBuild 'header-changed'
Assert-CacheCounts 1 1 1
Assert-ProgramValue 29

[IO.File]::WriteAllText($header, "#error CACHE_FIXTURE_INVALID_HEADER`n")
$failed = $false
try { Invoke-CheckBuild 'invalid-header' } catch { $failed = $true }
$failureLog = Join-Path $logDirectory 'build.log'
if (!$failed -or !(Test-Path -LiteralPath $failureLog) -or ([IO.File]::ReadAllText($failureLog) -notmatch 'CACHE_FIXTURE_INVALID_HEADER')) {
    throw "Expected a native compiler diagnostic for the invalid header. See $logDirectory"
}
Write-Host 'PASS: cold 0/2 hits, warm 2/2, changed header 1/2 with new executable output, invalid header rejected.'
