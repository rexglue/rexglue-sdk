param(
  [Parameter(Mandatory = $true)][string]$InstallDir,
  [Parameter(Mandatory = $true)][ValidateSet('Add', 'Remove')][string]$Action
)
$ErrorActionPreference = 'Stop'
$bin = Join-Path $InstallDir 'bin'
$registry = 'HKCU:\Software\ReXGlue\Installer'
$current = [Environment]::GetEnvironmentVariable('Path', 'User')
$parts = @($current -split ';' | Where-Object { $_ })
$contains = @($parts | Where-Object { $_.TrimEnd('\') -ieq $bin.TrimEnd('\') }).Count -gt 0
if ($Action -eq 'Add' -and !$contains) {
  New-Item -Path $registry -Force | Out-Null
  Set-ItemProperty -Path $registry -Name AddedPath -Value $bin
  [Environment]::SetEnvironmentVariable('Path', (($parts + $bin) -join ';'), 'User')
} elseif ($Action -eq 'Remove') {
  $added = (Get-ItemProperty -Path $registry -Name AddedPath -ErrorAction SilentlyContinue).AddedPath
  if ($added -and $added.TrimEnd('\') -ieq $bin.TrimEnd('\')) {
    $parts = @($parts | Where-Object { $_.TrimEnd('\') -ine $bin.TrimEnd('\') })
    [Environment]::SetEnvironmentVariable('Path', ($parts -join ';'), 'User')
    Remove-ItemProperty -Path $registry -Name AddedPath -ErrorAction SilentlyContinue
  }
}
Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class EnvironmentChange {
  [DllImport("user32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
  public static extern IntPtr SendMessageTimeout(IntPtr window, uint message, UIntPtr wParam,
      string lParam, uint flags, uint timeout, out UIntPtr result);
}
'@
$result = [UIntPtr]::Zero
[void][EnvironmentChange]::SendMessageTimeout([IntPtr]0xffff, 0x1a, [UIntPtr]::Zero, 'Environment', 2, 5000, [ref]$result)
