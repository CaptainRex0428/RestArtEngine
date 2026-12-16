<#
.SYNOPSIS
Build RestArtEngine locally and save a timing report.
.EXAMPLE
.\scripts\Build.ps1 -Configuration Release
.EXAMPLE
.\scripts\Build.ps1 -Backend CMake -Configure -Target All
.NOTES
Windows PowerShell 5.1 or PowerShell 7. Logs/reports stay in artifacts/build-assistant.
Jobs controls concurrent MSBuild projects; each MSVC project can also use /MP.
The default is one project at a time to avoid multiplying compiler processes.
#>
[CmdletBinding()]
param(
    [ValidateSet('Premake', 'CMake', 'FASTBuild')][string]$Backend = 'Premake',
    [ValidateSet('Debug', 'Release', 'Dist')][string]$Configuration = 'Debug',
    [ValidateSet('Engine', 'All')][string]$Target = 'Engine',
    [switch]$Rebuild,
    [switch]$Configure,
    [ValidateRange(1, 64)][int]$Jobs = 1,
    [string]$BuildDirectory = 'build/cmake-vs2022',
    [string]$CMakeExecutable,
    [string]$FBuildExecutable,
    [string]$CacheDirectory,
    [switch]$Distributed
)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
Import-Module (Join-Path $PSScriptRoot 'BuildSupport.psm1') -Force
$root = Split-Path -Parent $PSScriptRoot
$reportRoot = Join-Path $root 'artifacts/build-assistant'
$runDirectory = Join-Path $reportRoot ((Get-Date -Format 'yyyyMMdd-HHmmss') + '-' + [Guid]::NewGuid().ToString('N').Substring(0, 8))
[void][IO.Directory]::CreateDirectory($runDirectory)
$report = [ordered]@{
    schemaVersion = 1; backend = $Backend; configuration = $Configuration
    target = $Target; rebuild = [bool]$Rebuild; projectJobs = $Jobs
    startedUtc = [DateTime]::UtcNow.ToString('o'); status = 'failed'; exitCode = 1
    totalSeconds = 0; logDirectory = $runDirectory; compilerParallelEnabled = $null
    stages = @(); taskTimes = $null; error = $null
}
$total = [Diagnostics.Stopwatch]::StartNew()
$exitCode = 1
$lock = $null
function Find-AssistantTool([string]$ExplicitPath, [string]$Name, [string]$PortablePath) {
    if ($ExplicitPath) {
        $tool = Get-Item -LiteralPath $ExplicitPath -ErrorAction Stop
        if ($tool.PSIsContainer) { throw "Expected an executable file: $ExplicitPath" }
        return $tool.FullName
    }
    if (Test-Path -LiteralPath $PortablePath -PathType Leaf) { return $PortablePath }
    $tool = Get-Command $Name -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
    if (!$tool) { throw "$Name not found. Install the optional FASTBuild tools described in README or supply an explicit executable path." }
    return $tool.Source
}
function Invoke-Stage([string]$Name, [string]$Program, [string[]]$CommandArguments, [hashtable]$ChildEnvironment, [string]$WorkingDirectory = $root) {
    Write-Host "[RestArtEngine Build] $Name"
    $log = Join-Path $runDirectory "$Name.log"
    $result = Invoke-BuildProcess -FilePath $Program -Arguments $CommandArguments -WorkingDirectory $WorkingDirectory -LogPath $log -ChildEnvironment $ChildEnvironment
    $report.stages += [pscustomobject]@{ name = $Name; seconds = $result.seconds; exitCode = $result.exitCode; log = "$Name.log" }
    if ($Backend -eq 'FASTBuild' -and $Name -eq 'build') {
        $counts = [ordered]@{ Hits = $null; Misses = $null; Stores = $null }
        foreach ($line in [IO.File]::ReadLines($log)) {
            if ($line -match '^\s*-\s*(Hits|Misses|Stores)\s*:\s*(\d+)\b') { $counts[$Matches[1]] = [int]$Matches[2] }
        }
        $report.fastBuild.cache = $counts
    }
    $timingLog = Join-Path $runDirectory 'performance.log'
    if ($Name -eq 'build' -and (Test-Path -LiteralPath $timingLog)) { $report.taskTimes = Get-BuildTaskTimes $timingLog }
    if ($result.exitCode -ne 0) {
        $script:exitCode = $result.exitCode
        throw "$Name failed with exit code $($result.exitCode). See $log"
    }
}
try {
    # All assistant invocations share output trees. Hold an OS file lock until
    # completion; a crash releases it automatically. IDE builds remain external.
    try { $lock = [IO.File]::Open((Join-Path $reportRoot 'build.lock'), 'OpenOrCreate', 'ReadWrite', 'None') }
    catch { throw 'Another build assistant is running in this checkout. Wait for it to finish.' }
    if ($Backend -eq 'FASTBuild') {
        if ($Configuration -eq 'Dist') { throw 'Choose Debug or Release for FASTBuild.' }
        if ($PSBoundParameters.ContainsKey('BuildDirectory')) { throw 'FASTBuild keeps each configuration in its own build/fastbuild-<configuration> directory.' }
        . (Join-Path $PSScriptRoot 'FastBuild.ps1')
        $fastTree = Join-Path $root ('build/fastbuild-' + $Configuration.ToLowerInvariant())
        if (!$CacheDirectory) { $CacheDirectory = Join-Path $root 'artifacts/fastbuild-cache' }
        if (![IO.Path]::IsPathRooted($CacheDirectory)) { $CacheDirectory = Join-Path $root $CacheDirectory }
        $CacheDirectory = [IO.Path]::GetFullPath($CacheDirectory)
        $toolRoot = Join-Path $root 'artifacts/build-tools'
        $CMakeExecutable = Find-AssistantTool $CMakeExecutable 'cmake.exe' (Join-Path $toolRoot 'cmake-4.5.1-windows-x86_64/bin/cmake.exe')
        $FBuildExecutable = Find-AssistantTool $FBuildExecutable 'FBuild.exe' (Join-Path $toolRoot 'fastbuild-1.20/FBuild.exe')
        $threads = if ($PSBoundParameters.ContainsKey('Jobs')) { $Jobs } else { 0 }
        $report.projectJobs = $null
        $report.fastBuild = [ordered]@{ localWorkers = $threads; cacheDirectory = $CacheDirectory; distributedRequested = [bool]$Distributed }
        Invoke-RaFastBuild -Root $root -BuildDirectory $fastTree -Configuration $Configuration -Target $Target -Rebuild ([bool]$Rebuild) -Jobs $threads -CMakeExecutable $CMakeExecutable -FBuildExecutable $FBuildExecutable -CacheDirectory $CacheDirectory -Distributed ([bool]$Distributed) -RunDirectory $runDirectory
    } else {
        if ($Distributed -or $CacheDirectory -or $FBuildExecutable -or $CMakeExecutable) { throw 'Use -Backend FASTBuild for compiler caching and worker options.' }
        $msbuild = Find-BuildMSBuild
        if ($Backend -eq 'Premake') {
            $report.compilerParallelEnabled = $true
            $solution = Join-Path $root 'RestArtEngine.sln'
            $inputs = @('Build.lua', 'Config.lua', 'Dependencies.lua', 'Directory.lua', 'RestArtEngine.lua',
                'vendor/imgui.lua', 'scripts/Generate-RiderToolset.ps1', 'scripts/Copy-DxcRuntime.ps1',
                'scripts/Copy-DxcRuntime.targets', 'scripts/premake/premake5.exe', '.idea/RestArtEngine.sln.DotSettings.template')
            $fingerprint = @($inputs | ForEach-Object {
                $path = Join-Path $root $_
                if (Test-Path -LiteralPath $path) { "$_=$((Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash)" }
            })
            # Source membership changes require regeneration even if Lua is unchanged.
            $fingerprint += @(Get-PremakeSourcePaths -Root $root -Folders @(
                'src', 'app', 'include', 'Shaders', 'Content', 'vendor/imgui', 'vendor/ImGuizmo/src'))
            $signature = $fingerprint -join "`n"
            $stamp = Join-Path $reportRoot 'premake-inputs.txt'
            $outputs = @($solution, (Join-Path $root 'settings/RestArtEngine.vcxproj'), (Join-Path $root 'settings/DearImGui.vcxproj'), (Join-Path $root 'RestArtEngine.sln.DotSettings'))
            $missing = @($outputs | Where-Object { !(Test-Path -LiteralPath $_) }).Count -gt 0
            if ($Configure -or $missing -or !(Test-Path -LiteralPath $stamp) -or [IO.File]::ReadAllText($stamp) -cne $signature) {
                Invoke-Stage 'generate' (Join-Path $root 'scripts/premake/premake5.exe') @('--file=Build.lua', 'vs2022')
                [IO.File]::WriteAllText($stamp, $signature, [Text.UTF8Encoding]::new($false))
            }
        } else {
            if ($Configuration -eq 'Dist') { throw 'Dist is a Premake configuration. Use Debug or Release with CMake.' }
            if (![IO.Path]::IsPathRooted($BuildDirectory)) { $BuildDirectory = Join-Path $root $BuildDirectory }
            $BuildDirectory = [IO.Path]::GetFullPath($BuildDirectory)
            $cache = Join-Path $BuildDirectory 'CMakeCache.txt'
            if (Test-Path -LiteralPath $cache) {
                $cacheText = [IO.File]::ReadAllText($cache)
                if ($cacheText -notmatch '(?m)^CMAKE_HOME_DIRECTORY:INTERNAL=(.+)\r?$') { throw 'CMake cache has no source directory.' }
                if ([IO.Path]::GetFullPath($Matches[1].Trim()).TrimEnd('\', '/') -ine $root.TrimEnd('\', '/')) { throw 'BuildDirectory belongs to another source checkout.' }
                if ($cacheText -notmatch '(?m)^CMAKE_GENERATOR:INTERNAL=Visual Studio 17 2022\r?$' -or
                    $cacheText -notmatch '(?m)^CMAKE_GENERATOR_PLATFORM:INTERNAL=x64\r?$') {
                    throw 'This assistant currently supports the CMake Visual Studio 2022 x64 generator only.'
                }
            }
            if ($Configure -or !(Test-Path -LiteralPath $cache) -or !(Test-Path -LiteralPath (Join-Path $BuildDirectory 'RestArtEngine.sln'))) {
                $cmake = (Get-Command cmake -CommandType Application -ErrorAction Stop).Source
                Invoke-Stage 'configure' $cmake @('-S', $root, '-B', $BuildDirectory, '-G', 'Visual Studio 17 2022', '-A', 'x64', '-DRA_MP=ON')
            }
            $solution = Join-Path $BuildDirectory 'RestArtEngine.sln'
            $cacheText = [IO.File]::ReadAllText($cache)
            if ($cacheText -match '(?m)^RA_MP:BOOL=(.+)\r?$') {
                $report.compilerParallelEnabled = $Matches[1].Trim() -match '^(ON|TRUE|1)$'
            }
            if ($report.compilerParallelEnabled -eq $false) {
                Write-Warning 'The existing CMake cache has RA_MP disabled. Use -Configure to enable MSVC file-level parallel compilation.'
            }
        }
        $buildTarget = 'Build'
        if ($Rebuild) { $buildTarget = 'Rebuild' }
        if ($Target -eq 'Engine') {
            $buildTarget = 'RestArtEngine'
            if ($Rebuild) { $buildTarget += ':Rebuild' }
        }
        Invoke-Stage 'build' $msbuild @($solution, "/t:$buildTarget", "/p:Configuration=$Configuration", '/p:Platform=x64',
            "/m:$Jobs", '/nologo', '/nr:false', '/verbosity:minimal', '/clp:Summary',
            "/flp:LogFile=$(Join-Path $runDirectory 'performance.log');PerformanceSummary;Verbosity=normal;Encoding=UTF-8")
        if ($Backend -eq 'CMake') {
            # MSBuild may have run CMake's automatic regeneration for an old cache.
            $cacheText = [IO.File]::ReadAllText($cache)
            if ($cacheText -match '(?m)^RA_MP:BOOL=(.+)\r?$') {
                $report.compilerParallelEnabled = $Matches[1].Trim() -match '^(ON|TRUE|1)$'
            }
        }
    }
    $report.status = 'succeeded'
    $exitCode = 0
} catch {
    $report.error = $_.Exception.Message
    Write-Host "[RestArtEngine Build] $($report.error)" -ForegroundColor Red
} finally {
    $total.Stop()
    $report.exitCode = $exitCode
    $report.totalSeconds = [math]::Round($total.Elapsed.TotalSeconds, 3)
    $json = $report | ConvertTo-Json -Depth 8
    $reportPath = Join-Path $runDirectory 'report.json'
    try {
        [IO.File]::WriteAllText($reportPath, $json, [Text.UTF8Encoding]::new($false))
        # A rejected concurrent invocation must not replace the running build's latest report.
        if ($null -ne $lock) {
            [IO.File]::WriteAllText((Join-Path $reportRoot 'latest.json'), $json, [Text.UTF8Encoding]::new($false))
        }
    } finally {
        if ($null -ne $lock) { $lock.Dispose() }
    }
    Write-Host "[RestArtEngine Build] $($report.status), $($report.totalSeconds) s. Report: $reportPath"
    if ($null -ne $report.taskTimes) {
        Write-Host ('MSBuild task totals (may overlap; blank = unavailable): CL={0}s, Link={1}s, LIB={2}s' -f
            $report.taskTimes.compileTaskSeconds, $report.taskTimes.linkTaskSeconds, $report.taskTimes.libraryTaskSeconds)
    }
}
exit $exitCode
