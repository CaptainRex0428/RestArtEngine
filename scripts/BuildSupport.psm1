Set-StrictMode -Version Latest

# Quote one argument using the Windows CommandLineToArgvW/CRT convention.
# Always quote, including empty strings and paths ending in a backslash.
function ConvertTo-BuildArgument {
    param([AllowEmptyString()][string]$Value)
    '"' + [regex]::Replace([regex]::Replace($Value, '(\\*)"', '$1$1\"'), '(\\+)$', '$1$1') + '"'
}

function Invoke-BuildProcess {
    param(
        [Parameter(Mandatory)][string]$FilePath,
        [string[]]$Arguments = @(),
        [Parameter(Mandatory)][string]$WorkingDirectory,
        [Parameter(Mandatory)][string]$LogPath,
        [hashtable]$ChildEnvironment
    )
    $info = [Diagnostics.ProcessStartInfo]::new()
    $info.FileName = $FilePath
    $info.Arguments = ($Arguments | ForEach-Object { ConvertTo-BuildArgument $_ }) -join ' '
    $info.WorkingDirectory = $WorkingDirectory
    $info.UseShellExecute = $false
    $info.CreateNoWindow = $true
    $info.RedirectStandardOutput = $true
    $info.RedirectStandardError = $true

    # Some launchers supply duplicate environment keys differing only in case.
    # Rebuild only the child's environment, without dropping proxy settings or
    # logging values. Windows/MSBuild expect case-insensitive uniqueness.
    $environment = [Collections.Generic.Dictionary[string,string]]::new([StringComparer]::OrdinalIgnoreCase)
    $sourceEnvironment = if ($null -eq $ChildEnvironment) { [Environment]::GetEnvironmentVariables() } else { $ChildEnvironment }
    foreach ($entry in $sourceEnvironment.GetEnumerator()) {
        $environment[[string]$entry.Key] = [string]$entry.Value
    }
    if ($null -eq $ChildEnvironment) { $environment['VSLANG'] = '1033' }
    $info.EnvironmentVariables.Clear()
    foreach ($entry in $environment.GetEnumerator()) { $info.EnvironmentVariables[$entry.Key] = $entry.Value }

    $process = [Diagnostics.Process]::new()
    $process.StartInfo = $info
    $writer = [IO.StreamWriter]::new($LogPath, $false, [Text.UTF8Encoding]::new($false))
    $timer = [Diagnostics.Stopwatch]::StartNew()
    $started = $false
    try {
        if (!$process.Start()) { throw "Could not start $FilePath" }
        $started = $true
        $stdout = $process.StandardOutput.ReadLineAsync()
        $stderr = $process.StandardError.ReadLineAsync()
        while ($null -ne $stdout -or $null -ne $stderr) {
            $progressed = $false
            foreach ($stream in @('stdout', 'stderr')) {
                $pending = Get-Variable -Name $stream -ValueOnly
                if ($null -ne $pending -and $pending.IsCompleted) {
                    $progressed = $true
                    $line = $pending.GetAwaiter().GetResult()
                    if ($null -eq $line) { Set-Variable -Name $stream -Value $null }
                    else {
                        $writer.WriteLine($line)
                        Write-Host $line
                        if ($stream -eq 'stdout') { $stdout = $process.StandardOutput.ReadLineAsync() }
                        else { $stderr = $process.StandardError.ReadLineAsync() }
                    }
                }
            }
            if (!$progressed) { Start-Sleep -Milliseconds 5 }
        }
        $process.WaitForExit()
        [pscustomobject]@{ exitCode = $process.ExitCode; seconds = [math]::Round($timer.Elapsed.TotalSeconds, 3) }
    } finally {
        $timer.Stop()
        try {
          if ($started -and !$process.HasExited) {
            # Stop only this invocation's process tree before releasing its lock.
            $stopInfo = [Diagnostics.ProcessStartInfo]::new()
            $stopInfo.FileName = Join-Path $env:SystemRoot 'System32/taskkill.exe'
            $stopInfo.Arguments = "/PID $($process.Id) /T /F"
            $stopInfo.UseShellExecute = $false
            $stopInfo.CreateNoWindow = $true
            $stopInfo.RedirectStandardOutput = $true
            $stopInfo.RedirectStandardError = $true
            $stopProcess = [Diagnostics.Process]::Start($stopInfo)
            $stopProcess.WaitForExit()
            $stopProcess.Dispose()
          }
        } finally {
            $writer.Dispose()
            $process.Dispose()
        }
    }
}

function Get-PremakeSourcePaths {
    param(
        [Parameter(Mandatory)][string]$Root,
        [Parameter(Mandatory)][string[]]$Folders
    )
    # Sort-Object can order '.' and '_' differently in Windows PowerShell
    # and PowerShell 7. The same source set must produce the same stamp.
    [string[]]$paths = @(foreach ($folder in $Folders) {
        Get-ChildItem -LiteralPath (Join-Path $Root $folder) -Recurse -File |
            Where-Object { $_.Extension -in @('.cpp', '.c', '.h', '.inl', '.hlsl', '.hlsli', '.rasset') } |
            ForEach-Object { $_.FullName.Substring($Root.Length) }
    })
    [Array]::Sort($paths, [StringComparer]::Ordinal)
    return $paths
}

function Find-BuildMSBuild {
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio/Installer/vswhere.exe'
    if (!(Test-Path -LiteralPath $vswhere)) { throw 'Install Visual Studio 2022 or Build Tools 2022 with the C++ workload.' }
    $installations = & $vswhere -products '*' -version '[17.0,18.0)' -sort -requires Microsoft.Component.MSBuild Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if ($LASTEXITCODE -ne 0) { throw "vswhere failed: $LASTEXITCODE" }
    foreach ($installation in $installations) {
        $candidate = Join-Path $installation 'MSBuild/Current/Bin/amd64/MSBuild.exe'
        $props = Join-Path $installation 'MSBuild/Microsoft/VC/v170/Platforms/x64/PlatformToolsets/v143/Toolset.props'
        if ((Test-Path -LiteralPath $candidate) -and (Test-Path -LiteralPath $props)) { return $candidate }
    }
    throw 'VS 2022 x64 MSBuild / MSVC v143 was not found. Install the C++ workload and Windows SDK.'
}

function Get-BuildTaskTimes {
    param([string]$LogPath)
    $result = [ordered]@{ compileTaskSeconds = $null; linkTaskSeconds = $null; libraryTaskSeconds = $null }
    $names = @{ CL = 'compileTaskSeconds'; Link = 'linkTaskSeconds'; LIB = 'libraryTaskSeconds' }
    # These are MSBuild task totals, NOT exclusive wall-clock phases. In a
    # parallel build they can overlap. Missing lines mean unknown, not zero.
    $inTasks = $false
    foreach ($line in [IO.File]::ReadLines($LogPath)) {
        if ($line -match '^(Task Performance Summary|\u4efb\u52a1\u6027\u80fd\u6458\u8981)[:\uFF1A]\s*$') { $inTasks = $true; continue }
        if ($inTasks -and $line -match '^\s*(\d+)\s+(?:ms|\u6beb\u79d2)\s+(CL|Link|LIB)\s+\d+\s+(?:calls?|\u6b21\u8c03\u7528)\s*$') {
            $result[$names[$Matches[2]]] = [double]$Matches[1] / 1000
        }
    }
    [pscustomobject]$result
}

Export-ModuleMember -Function ConvertTo-BuildArgument, Invoke-BuildProcess, Get-PremakeSourcePaths, Find-BuildMSBuild, Get-BuildTaskTimes
