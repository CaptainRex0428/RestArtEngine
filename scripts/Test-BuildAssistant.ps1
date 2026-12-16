$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
Import-Module (Join-Path $PSScriptRoot 'BuildSupport.psm1') -Force
$testRoot = Join-Path (Split-Path -Parent $PSScriptRoot) ('artifacts/build-assistant-tests/' + [Guid]::NewGuid().ToString('N'))
[void][IO.Directory]::CreateDirectory($testRoot)
function Assert-BuildTest([bool]$Condition, [string]$Message) {
    if (!$Condition) { throw $Message }
}

Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class BuildArgvTest {
    [DllImport("shell32.dll", SetLastError=true, CharSet=CharSet.Unicode)]
    static extern IntPtr CommandLineToArgvW(string commandLine, out int count);
    [DllImport("kernel32.dll")] static extern IntPtr LocalFree(IntPtr pointer);
    public static string[] Parse(string commandLine) {
        int count;
        IntPtr pointer = CommandLineToArgvW(commandLine, out count);
        if (pointer == IntPtr.Zero) throw new Exception("CommandLineToArgvW failed");
        try {
            string[] result = new string[count];
            for (int i = 0; i < count; ++i)
                result[i] = Marshal.PtrToStringUni(Marshal.ReadIntPtr(pointer, i * IntPtr.Size));
            return result;
        } finally { LocalFree(pointer); }
    }
}
'@
$unicodePath = -join @([char]0x4e2d, [char]0x6587, [char]0x8def, [char]0x5f84)
$arguments = @('', 'plain', 'two words', 'C:\path with spaces\', 'embedded"quote', 'back\"quote', 'semi;colon', '$(literal)', $unicodePath)
$commandLine = 'program.exe ' + (($arguments | ForEach-Object { ConvertTo-BuildArgument $_ }) -join ' ')
$parsed = [BuildArgvTest]::Parse($commandLine)
Assert-BuildTest ($parsed.Count -eq $arguments.Count + 1) 'Argument count changed.'
for ($i = 0; $i -lt $arguments.Count; ++$i) {
    Assert-BuildTest ($parsed[$i + 1] -ceq $arguments[$i]) "Argument $i did not round trip."
}

$sourceFolder = Join-Path $testRoot 'src'
[void][IO.Directory]::CreateDirectory($sourceFolder)
foreach ($name in @('imgui_demo.cpp', 'imgui.h', 'imgui.cpp', 'imgui.obj')) {
    [IO.File]::WriteAllText((Join-Path $sourceFolder $name), '')
}
$paths = @(Get-PremakeSourcePaths -Root $testRoot -Folders @('src'))
Assert-BuildTest (($paths -join '|') -ceq '\src\imgui.cpp|\src\imgui.h|\src\imgui_demo.cpp') 'Premake paths must use ordinal ordering and exclude build outputs.'

$childCode = '[Console]::Out.WriteLine("child output"); [Console]::Error.WriteLine("child diagnostic"); if ($env:VSLANG -ne "1033") { exit 9 }; exit 7'
$encoded = [Convert]::ToBase64String([Text.Encoding]::Unicode.GetBytes($childCode))
$shellPath = (Get-Process -Id $PID).Path
$log = Join-Path $testRoot 'child.log'
$result = Invoke-BuildProcess $shellPath @('-NoProfile', '-EncodedCommand', $encoded) $testRoot $log
Assert-BuildTest ($result.exitCode -eq 7) 'Native failure exit code was not preserved.'
$output = [IO.File]::ReadAllText($log)
Assert-BuildTest ($output.Contains('child output') -and $output.Contains('child diagnostic')) 'stdout/stderr missing from log.'

$fixture = Join-Path $testRoot 'timing.log'
[IO.File]::WriteAllText($fixture, "Target Performance Summary:`r`n  9999 ms  Link  1 calls`r`nTask Performance Summary:`r`n  1234 ms  CL  2 calls`r`n  200 ms  Link  1 calls`r`n")
$times = Get-BuildTaskTimes $fixture
Assert-BuildTest ($times.compileTaskSeconds -eq 1.234 -and $times.linkTaskSeconds -eq 0.2) 'Task timing parsing failed.'
Assert-BuildTest ($null -eq $times.libraryTaskSeconds) 'Missing timing must be unknown, not zero.'
$chineseSummary = [regex]::Unescape('\u4efb\u52a1\u6027\u80fd\u6458\u8981:\r\n  1234 \u6beb\u79d2 CL 2 \u6b21\u8c03\u7528\r\n  200 \u6beb\u79d2 Link 1 \u6b21\u8c03\u7528\r\n')
[IO.File]::WriteAllText($fixture, $chineseSummary)
$times = Get-BuildTaskTimes $fixture
Assert-BuildTest ($times.compileTaskSeconds -eq 1.234 -and $times.linkTaskSeconds -eq 0.2) 'Chinese task timing parsing failed.'
Write-Host 'PASS: argument round trip, Premake source order, process failure, stdout/stderr, child language and timing semantics.'
