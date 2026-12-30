@echo off
rem SPDX-License-Identifier: LGPL-3.0-or-later
rem Copyright (C) 2026 Denes Tornyi
rem
rem Removes what install.bat installed.
setlocal EnableExtensions DisableDelayedExpansion

set "SELF_BAT=%~f0"
set "SELF_ARGS="
set "ELEVATED="
if /I "%~1"=="--elevated" set "ELEVATED=1"

net session >nul 2>&1
if errorlevel 1 (
    if defined ELEVATED (
        echo Error: Administrator privileges are required.
        exit /b 1
    )
    echo Requesting Administrator privileges...
    powershell -NoProfile -Command "$q = [char]34; $p = Start-Process -FilePath $env:ComSpec -ArgumentList ('/c ' + $q + $q + $env:SELF_BAT + $q + ' --elevated' + $env:SELF_ARGS + $q) -Verb RunAs -Wait -PassThru; exit $p.ExitCode"
    exit /b
)

set "INSTALL_DIR=%SystemDrive%\opt\bin"
call :uninstall
set "RESULT=%errorlevel%"
rem otherwise the window opened by UAC would close at the end
if defined ELEVATED pause
if not "%RESULT%"=="0" exit /b 1
if /I not "%~f0"=="%INSTALL_DIR%\uninstall-winbtrfs.bat" (
    if exist "%INSTALL_DIR%\uninstall-winbtrfs.bat" del /F /Q "%INSTALL_DIR%\uninstall-winbtrfs.bat" >nul 2>&1
    exit /b 0
)
rem The installed copy deletes itself. The goto ends the batch file, and the rest of the line has
rem already been read.
(goto) 2>nul & del /F /Q "%~f0" & ver >nul

:uninstall
echo Uninstalling WinBtrfs driver...
for %%K in (0 1 2 3) do reg delete "HKCR\CLSID\{2690B74F-F353-422D-BB12-401581EEF8F%%K}" /f >nul 2>&1
reg delete "HKCR\*\ShellEx\PropertySheetHandlers\WinBtrfs" /f >nul 2>&1
for %%K in ("Directory\Background\ShellEx\ContextMenuHandlers" "Drive\ShellEx\PropertySheetHandlers" "Folder\ShellEx\ContextMenuHandlers" "Folder\ShellEx\PropertySheetHandlers") do reg delete "HKCR\%%~K\WinBtrfs" /f >nul 2>&1
rem The installed files belong to TrustedInstaller and administrators can't delete them, so take
rem ownership first.
powershell -NoProfile -Command ^
    "Get-ChildItem $env:SystemRoot\INF\oem*.inf | Where-Object { Select-String -Quiet -SimpleMatch -Path $_.FullName 'ROOT\btrfs' } | ForEach-Object { pnputil /delete-driver $_.Name /force | Out-Null };" ^
    "foreach ($s in 'Root', 'TrustedPublisher') { Get-ChildItem ('Cert:\LocalMachine\' + $s) | Where-Object { $_.Subject -eq ('CN=WinBtrfs on ' + $env:COMPUTERNAME) } | Remove-Item };" ^
    "$m = Add-Type -PassThru -Namespace WinBtrfs -Name File -MemberDefinition '[DllImport(\"kernel32.dll\", CharSet = CharSet.Unicode)] public static extern bool MoveFileEx(string from, IntPtr to, int flags);';" ^
    "$left = 0;" ^
    "foreach ($f in 'drivers\btrfs.sys', 'shellbtrfs.dll', 'ubtrfs.dll', 'mkbtrfs.exe') { $p = Join-Path $env:SystemRoot ('System32\' + $f);" ^
    "  if (Test-Path $p) { takeown /A /F $p | Out-Null; icacls $p /grant '*S-1-5-32-544:F' | Out-Null; Remove-Item -Force $p -ErrorAction SilentlyContinue;" ^
    "    if ((Test-Path $p) -and -not $m::MoveFileEx($p, [IntPtr]::Zero, 4)) { Write-Host ('Error: ' + $p + ' cannot be deleted.'); $left = 1 } } };" ^
    "exit $left"
set "FILES_LEFT=%errorlevel%"
sc delete btrfs >nul 2>&1
rem Remove the device after a restart, once the driver isn't running. Removing it while volumes are
rem mounted can hang Windows.
reg add "HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\RunOnce" /v WinBtrfs /d "pnputil /remove-device ROOT\BTRFS\0000" /f >nul

echo Removing installed WinBtrfs files from %INSTALL_DIR%...
if exist "%INSTALL_DIR%\btrfs.exe" del /F /Q "%INSTALL_DIR%\btrfs.exe" >nul 2>&1

echo Checking system PATH cleanup...
powershell -NoProfile -Command ^
    "$dir = $env:INSTALL_DIR.TrimEnd('\');" ^
    "$other = @(Get-ChildItem -Path $dir -ErrorAction SilentlyContinue | Where-Object { $_.Name -notin 'uninstall-winluks.bat', 'uninstall-winext4.bat', 'uninstall-winbtrfs.bat', 'uninstall-volume-drivers.bat' });" ^
    "if ($other.Count -eq 0) {" ^
    "  $cur = [Environment]::GetEnvironmentVariable('Path', 'Machine');" ^
    "  if ($cur) { $parts = $cur -split ';' | Where-Object { $_ -ne '' };" ^
    "    $kept = @($parts | Where-Object { $_.TrimEnd('\') -ine $dir });" ^
    "    if ($kept.Count -ne $parts.Count) { [Environment]::SetEnvironmentVariable('Path', ($kept -join ';'), 'Machine'); Write-Host ('Removed ' + $dir + ' from system PATH.') } }" ^
    "} else { Write-Host ('Kept ' + $dir + ' in PATH (other tools still installed).') }"

if not "%FILES_LEFT%"=="0" exit /b 1
echo WinBtrfs uninstallation complete. Restart Windows to unload btrfs.sys.
exit /b 0
