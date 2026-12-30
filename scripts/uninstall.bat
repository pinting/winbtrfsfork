@echo off
rem SPDX-License-Identifier: LGPL-3.0-or-later
rem Copyright (C) 2026 Denes Tornyi
rem
rem Removes what install.bat installed.
setlocal EnableExtensions DisableDelayedExpansion

set "SELF_BAT=%~f0"
set "ELEVATED="
if /I "%~1"=="--elevated" set "ELEVATED=1"

net session >nul 2>&1
if errorlevel 1 (
    if defined ELEVATED (
        echo Error: Administrator privileges are required.
        exit /b 1
    )
    echo Requesting Administrator privileges...
    rem the folder can't be removed while this window is in it
    cd /d "%SystemRoot%"
    powershell -NoProfile -Command "$q = [char]34; $p = Start-Process -FilePath $env:ComSpec -ArgumentList ('/c ' + $q + $q + $env:SELF_BAT + $q + ' --elevated' + $q) -Verb RunAs -Wait -PassThru; exit $p.ExitCode"
    exit /b
)

set "ROOT_DIR=%SystemDrive%\opt\volume-drivers"
set "INSTALL_DIR=%ROOT_DIR%\winbtrfs"
set "BIN_DIR=%INSTALL_DIR%\bin"
rem A prompt that is in the folder ends up in C:\opt, as the folder couldn't be removed otherwise.
set "LEAVE=ver"
call set "REST=%%CD:%INSTALL_DIR%=%%"
if not "%REST%"=="%CD%" set "LEAVE=cd /d %SystemDrive%\opt"
cd /d "%SystemRoot%"

call :uninstall
set "RC=%errorlevel%"
rem otherwise the window opened by UAC would close at the end
if defined ELEVATED pause
if not "%RC%"=="0" exit /b 1
if /I not "%~f0"=="%INSTALL_DIR%\uninstall.bat" (
    if exist "%INSTALL_DIR%\uninstall.bat" del /F /Q "%INSTALL_DIR%\uninstall.bat" >nul 2>&1
    rmdir "%INSTALL_DIR%" >nul 2>&1
    rmdir "%ROOT_DIR%" >nul 2>&1
    exit /b 0
)
rem The installed copy deletes itself. The goto ends the batch file, and the rest of the line has
rem already been read.
(goto) 2>nul & %LEAVE% >nul & del /F /Q "%~f0" & rmdir "%INSTALL_DIR%" >nul 2>&1 & rmdir "%ROOT_DIR%" >nul 2>&1 & ver >nul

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
    "foreach ($f in 'drivers\btrfs.sys', 'shellbtrfs.dll', 'ubtrfs.dll') { $p = Join-Path $env:SystemRoot ('System32\' + $f);" ^
    "  if (Test-Path $p) { takeown /A /F $p | Out-Null; icacls $p /grant '*S-1-5-32-544:F' | Out-Null; Remove-Item -Force $p -ErrorAction SilentlyContinue;" ^
    "    if ((Test-Path $p) -and -not $m::MoveFileEx($p, [IntPtr]::Zero, 4)) { Write-Host ('Error: ' + $p + ' cannot be deleted.'); $left = 1 } } };" ^
    "exit $left"
set "FILES_LEFT=%errorlevel%"
sc delete btrfs >nul 2>&1
rem Remove the device after a restart, once the driver isn't running. Removing it while volumes are
rem mounted can hang Windows.
reg add "HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\RunOnce" /v WinBtrfs /d "pnputil /remove-device ROOT\BTRFS\0000" /f >nul

echo Removing installed WinBtrfs files from %INSTALL_DIR%...
del /F /Q "%BIN_DIR%\btrfs.exe" "%BIN_DIR%\mkbtrfs.exe" >nul 2>&1
for %%F in (btrfs.inf btrfs-vol.inf btrfs.cat btrfs.sys shellbtrfs.dll ubtrfs.dll) do del /F /Q "%INSTALL_DIR%\%%F" >nul 2>&1
rem this only removes it if it's empty
rmdir "%BIN_DIR%" >nul 2>&1

echo Checking system PATH...
powershell -NoProfile -Command ^
    "$ErrorActionPreference = 'Stop'; $dir = $env:BIN_DIR;" ^
    "$key = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey('SYSTEM\CurrentControlSet\Control\Session Manager\Environment', $true);" ^
    "$cur = [string]$key.GetValue('Path', '', 'DoNotExpandEnvironmentNames'); if (-not $cur) { throw 'the system PATH is empty' };" ^
    "$parts = @($cur -split ';' | Where-Object { $_ -ne '' });" ^
    "$new = @($parts | Where-Object { $_.TrimEnd('\') -ine $dir });" ^
    "if (Compare-Object $parts $new) { $key.SetValue('Path', ($new -join ';'), 'ExpandString'); [Environment]::SetEnvironmentVariable('VolumeDriversPath', $null, 'Machine'); Write-Host 'Changed the system PATH.' }"

if not "%FILES_LEFT%"=="0" exit /b 1
echo WinBtrfs uninstallation complete. Restart Windows to unload btrfs.sys.
exit /b 0
