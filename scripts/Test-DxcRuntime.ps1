# Tests runtime deployment with fake SDK files, without building the engine or
# touching installed SDKs. Each run keeps isolated logs under artifacts/.
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
Import-Module (Join-Path $PSScriptRoot 'BuildSupport.psm1') -Force

$testRoot = Join-Path (Split-Path -Parent $PSScriptRoot) ('artifacts/dxc-runtime-tests/' + [Guid]::NewGuid().ToString('N'))
[void][IO.Directory]::CreateDirectory($testRoot)
$msbuild = Find-BuildMSBuild
$kits = Join-Path $testRoot 'Fake Kits'
$outDirectory = Join-Path $testRoot 'output'
$objectDirectory = Join-Path $testRoot 'obj'

function Assert-DxcTest([bool]$Condition, [string]$Message) {
    if (!$Condition) { throw $Message }
}

function New-DxcTestPair([string]$KitsDirectory, [string]$Version) {
    $directory = Join-Path $KitsDirectory "bin/$Version/x64"
    [void][IO.Directory]::CreateDirectory($directory)
    [IO.File]::WriteAllText((Join-Path $directory 'dxcompiler.dll'), "compiler-$Version")
    [IO.File]::WriteAllText((Join-Path $directory 'dxil.dll'), "validator-$Version")
}

New-DxcTestPair $kits '10.0.9000.0'
New-DxcTestPair $kits '10.0.10000.0'
$project = Join-Path $testRoot 'fixture.proj'
# Include spaces and a trailing backslash in the root, as SDK registry values
# do. Escape XML separately from the command-line quoting in BuildSupport.
$kitsXml = [Security.SecurityElement]::Escape($kits + '\')
$objectXml = [Security.SecurityElement]::Escape($objectDirectory + '\')
$outXml = [Security.SecurityElement]::Escape($outDirectory + '\')
$targetsXml = [Security.SecurityElement]::Escape((Join-Path $PSScriptRoot 'Copy-DxcRuntime.targets'))
$projectXml = @"
<Project xmlns="http://schemas.microsoft.com/developer/msbuild/2003">
  <PropertyGroup>
    <Platform>x64</Platform>
    <WindowsTargetPlatformVersion>10.0.99999.0</WindowsTargetPlatformVersion>
    <RaDxcKitsRoot>$kitsXml</RaDxcKitsRoot>
    <IntDir>$objectXml</IntDir>
    <OutDir>$outXml</OutDir>
  </PropertyGroup>
  <Target Name="Build" />
  <Import Project="$targetsXml" />
</Project>
"@
[IO.File]::WriteAllText($project, $projectXml)

function Invoke-DxcTestBuild([string]$Name, [string[]]$ExtraArguments = @()) {
    $log = Join-Path $testRoot ($Name + '.log')
    $arguments = @($project, '/t:Build', '/nologo', '/v:m') + $ExtraArguments
    $result = Invoke-BuildProcess -FilePath $msbuild -Arguments $arguments -WorkingDirectory $testRoot -LogPath $log
    Assert-DxcTest ($result.exitCode -eq 0) "DXC fixture '$Name' failed with exit code $($result.exitCode). See $log"
    return [IO.File]::ReadAllText($log)
}

$compilerOutput = Join-Path $outDirectory 'dxcompiler.dll'
$validatorOutput = Join-Path $outDirectory 'dxil.dll'
$selectionFile = Join-Path $objectDirectory 'dxc-runtime.path'
$null = Invoke-DxcTestBuild 'first'
Assert-DxcTest ([IO.File]::ReadAllText($compilerOutput) -eq 'compiler-10.0.10000.0') 'Fallback did not choose the highest numeric SDK version.'
Assert-DxcTest ([IO.File]::ReadAllText($validatorOutput) -eq 'validator-10.0.10000.0') 'Fallback did not deploy a matching DLL pair.'

$compilerTime = [IO.File]::GetLastWriteTimeUtc($compilerOutput)
$validatorTime = [IO.File]::GetLastWriteTimeUtc($validatorOutput)
$selectionTime = [IO.File]::GetLastWriteTimeUtc($selectionFile)
$noop = Invoke-DxcTestBuild 'noop'
Assert-DxcTest (!$noop.Contains('Resolved DXC')) 'No-op build reran SDK discovery.'
Assert-DxcTest ([IO.File]::GetLastWriteTimeUtc($selectionFile) -eq $selectionTime) 'No-op build rewrote the SDK selection.'
Assert-DxcTest ([IO.File]::GetLastWriteTimeUtc($compilerOutput) -eq $compilerTime) 'No-op build recopied dxcompiler.dll.'
Assert-DxcTest ([IO.File]::GetLastWriteTimeUtc($validatorOutput) -eq $validatorTime) 'No-op build recopied dxil.dll.'

Remove-Item -LiteralPath $validatorOutput
$null = Invoke-DxcTestBuild 'restore'
Assert-DxcTest ([IO.File]::ReadAllText($validatorOutput) -eq 'validator-10.0.10000.0') 'Deleted destination DLL was not restored.'

$preferredSdk = @('/p:WindowsTargetPlatformVersion=10.0.9000.0')
$null = Invoke-DxcTestBuild 'preferred' $preferredSdk
Assert-DxcTest ([IO.File]::ReadAllText($compilerOutput) -eq 'compiler-10.0.9000.0') 'Requested SDK did not take precedence.'
$preferredCompiler = Join-Path $kits 'bin/10.0.9000.0/x64/dxcompiler.dll'
[IO.File]::WriteAllText($preferredCompiler, 'updated-compiler')
$null = Invoke-DxcTestBuild 'updated' $preferredSdk
Assert-DxcTest ([IO.File]::ReadAllText($compilerOutput) -eq 'updated-compiler') 'Updated SDK DLL was not deployed.'

Remove-Item -LiteralPath (Join-Path $kits 'bin/10.0.9000.0/x64/dxil.dll')
$null = Invoke-DxcTestBuild 'fallback' $preferredSdk
Assert-DxcTest ([IO.File]::ReadAllText($compilerOutput) -eq 'compiler-10.0.10000.0') 'Incomplete preferred SDK pair did not fall back.'
Assert-DxcTest ([IO.File]::ReadAllText($validatorOutput) -eq 'validator-10.0.10000.0') 'Fallback mixed DLLs from different SDK versions.'

$emptyKits = Join-Path $testRoot 'Initially Empty Kits'
[void][IO.Directory]::CreateDirectory((Join-Path $emptyKits 'bin'))
$emptyArguments = @("/p:RaDxcKitsRoot=$emptyKits\", "/p:IntDir=$testRoot\empty-obj\", "/p:OutDir=$testRoot\empty-out\")
$null = Invoke-DxcTestBuild 'missing' $emptyArguments
$emptySelection = Join-Path $testRoot 'empty-obj/dxc-runtime.path'
Assert-DxcTest ([IO.File]::ReadAllText($emptySelection) -eq '') 'Unavailable SDK selection was not recorded.'
$emptySelectionTime = [IO.File]::GetLastWriteTimeUtc($emptySelection)
$null = Invoke-DxcTestBuild 'missing-noop' $emptyArguments
Assert-DxcTest ([IO.File]::GetLastWriteTimeUtc($emptySelection) -eq $emptySelectionTime) 'Unavailable SDK was rediscovered on a no-op build.'

New-DxcTestPair $emptyKits '10.0.77777.0'
$null = Invoke-DxcTestBuild 'new-sdk' $emptyArguments
Assert-DxcTest ([IO.File]::ReadAllText((Join-Path $testRoot 'empty-out/dxcompiler.dll')) -eq 'compiler-10.0.77777.0') 'SDK installed after an empty discovery was not detected.'
Assert-DxcTest ([IO.File]::ReadAllText((Join-Path $testRoot 'empty-out/dxil.dll')) -eq 'validator-10.0.77777.0') 'New SDK validator was not deployed.'

Write-Host 'PASS: SDK preference/fallback, no-op, missing output repair, source update, incomplete pair, empty SDK and later installation.'
Write-Host "Fixture logs: $testRoot"
