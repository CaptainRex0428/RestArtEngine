# Internal backend of Build.ps1. CMake's FASTBuild generator records its
# process environment in the generated graph, so give it an explicit toolchain
# environment even when the assistant was launched from a developer shell.
function Get-RaFastBuildEnvironment {
    $msbuildDir = Split-Path -Parent (Find-BuildMSBuild)
    $vcvarsDir = [IO.Path]::GetFullPath((Join-Path $msbuildDir '../../../../VC/Auxiliary/Build'))
    if (!(Test-Path -LiteralPath (Join-Path $vcvarsDir 'vcvars64.bat'))) {
        throw 'VS 2022 x64 C++ environment setup (vcvars64.bat) was not found.'
    }
    $info = [Diagnostics.ProcessStartInfo]::new()
    $info.FileName = Join-Path $env:SystemRoot 'System32/cmd.exe'
    $info.WorkingDirectory = $vcvarsDir
    $info.Arguments = '/d /u /c "call vcvars64.bat >nul && set"'
    $info.UseShellExecute = $false
    $info.CreateNoWindow = $true
    $info.RedirectStandardError = $true
    $info.RedirectStandardOutput = $true
    $info.StandardOutputEncoding = [Text.Encoding]::Unicode
    $info.EnvironmentVariables.Clear()
    $windowsKeys = @('SystemRoot','SystemDrive','windir','ComSpec','PATHEXT','TEMP','TMP',
        'ProgramFiles','ProgramFiles(x86)','ProgramW6432','ProgramData','USERPROFILE',
        'LOCALAPPDATA','APPDATA','PROCESSOR_ARCHITECTURE','NUMBER_OF_PROCESSORS')
    foreach ($key in $windowsKeys) {
        $value = [Environment]::GetEnvironmentVariable($key)
        if ($value) { $info.EnvironmentVariables[$key] = $value }
    }
    $system = Join-Path $env:SystemRoot 'System32'
    $info.EnvironmentVariables['Path'] = "$system;$env:SystemRoot;$system\Wbem;$system\WindowsPowerShell\v1.0"
    $process = [Diagnostics.Process]::Start($info)
    try {
        $errors = $process.StandardError.ReadToEndAsync()
        $output = $process.StandardOutput.ReadToEnd()
        $process.WaitForExit()
        $null = $errors.GetAwaiter().GetResult()
        if ($process.ExitCode -ne 0) { throw "VS 2022 x64 C++ environment setup failed ($($process.ExitCode))." }
    } finally { $process.Dispose() }

    $toolKeys = $windowsKeys + @('Path','INCLUDE','LIB','LIBPATH','VCToolsInstallDir','WindowsSdkDir',
        'WindowsSDKVersion','UniversalCRTSdkDir','UCRTVersion','VSINSTALLDIR','VCINSTALLDIR')
    $environment = @{}
    foreach ($line in $output -split '\r?\n') {
        $pair = $line -split '=', 2
        if ($pair.Length -eq 2 -and $pair[0] -in $toolKeys) { $environment[$pair[0]] = $pair[1] }
    }
    if (!$environment.INCLUDE -or !$environment.LIB -or !$environment.VCToolsInstallDir) {
        throw 'VS environment setup returned incomplete include, library, or compiler paths.'
    }
    return $environment
}

function Invoke-RaFastBuild {
    param(
        [string]$Root, [string]$BuildDirectory, [string]$Configuration, [string]$Target,
        [bool]$Rebuild, [int]$Jobs, [string]$CMakeExecutable, [string]$FBuildExecutable,
        [string]$CacheDirectory, [bool]$Distributed, [string]$RunDirectory
    )
    if ($Configuration -notin @('Debug','Release')) { throw 'FASTBuild supports Debug and Release.' }
    $cachePath = Join-Path $BuildDirectory 'CMakeCache.txt'
    if (Test-Path -LiteralPath $cachePath) {
        $existing = [IO.File]::ReadAllText($cachePath)
        if ($existing -notmatch '(?m)^CMAKE_HOME_DIRECTORY:INTERNAL=([^\r\n]+)' -or
            [IO.Path]::GetFullPath($Matches[1]) -ine [IO.Path]::GetFullPath($Root)) {
            throw 'FASTBuild directory belongs to another source checkout.'
        }
        if ($existing -notmatch '(?m)^CMAKE_GENERATOR:INTERNAL=FASTBuild\r?$') {
            throw 'The existing build directory uses a different CMake generator.'
        }
    }
    $child = Get-RaFastBuildEnvironment
    $compilerDir = Join-Path $child.VCToolsInstallDir 'bin/Hostx64/x64'
    $compiler = Join-Path $compilerDir 'cl.exe'
    if (!(Test-Path -LiteralPath $compiler)) { throw 'VS 2022 x64 cl.exe was not found.' }
    $child.Path = "$(Split-Path -Parent $CMakeExecutable);$(Split-Path -Parent $FBuildExecutable);$($child.Path)"
    [void][IO.Directory]::CreateDirectory($CacheDirectory)

    # The generator builds the Compiler.ExtraFiles list for the selected MSVC,
    # including the installed locale's resource DLLs for a remote worker.
    $configArgs = @('-S', $Root, '-B', $BuildDirectory, '-G', 'FASTBuild',
        "-DCMAKE_MAKE_PROGRAM:FILEPATH=$FBuildExecutable", "-DCMAKE_CXX_COMPILER:FILEPATH=$compiler",
        "-DCMAKE_BUILD_TYPE:STRING=$Configuration", '-DCMAKE_POLICY_DEFAULT_CMP0141=NEW',
        '-DCMAKE_MSVC_DEBUG_INFORMATION_FORMAT:STRING=$<$<CONFIG:Debug>:Embedded>',
        "-DCMAKE_FASTBUILD_CACHE_PATH:PATH=$CacheDirectory", '-DCMAKE_FASTBUILD_USE_LIGHTCACHE:BOOL=OFF')
    # Reconfigure before the build for membership changes in the CMake graph.
    # This also refreshes cached VS/SDK paths without maintaining a second
    # build file dependency scanner in the assistant.
    Invoke-Stage 'configure' $CMakeExecutable $configArgs $child $Root
    $argsList = @('-cache', '-summary', '-noprogress', '-report=json')
    if ($Rebuild) { $argsList += '-clean' }
    if ($Jobs -gt 0) { $argsList += "-j$Jobs" }
    if ($Distributed) {
        $argsList += '-dist'
        foreach ($key in @('FASTBUILD_WORKERS','FASTBUILD_BROKERAGE_PATH')) {
            $value = [Environment]::GetEnvironmentVariable($key)
            if ($value) { $child[$key] = $value }
        }
    }
    if ($Target -eq 'Engine') { $argsList += 'RestArtEngine' } else { $argsList += 'all' }
    $nativeReport = Join-Path $BuildDirectory 'report.json'
    $startTime = [DateTime]::UtcNow
    try { Invoke-Stage 'build' $FBuildExecutable $argsList $child $BuildDirectory }
    finally {
        if ((Test-Path -LiteralPath $nativeReport) -and [IO.File]::GetLastWriteTimeUtc($nativeReport) -ge $startTime) {
            [IO.File]::Copy($nativeReport, (Join-Path $RunDirectory 'fastbuild-report.json'), $true)
        }
    }
}
