@echo off
rem SPDX-License-Identifier: LGPL-3.0-or-later
rem Copyright (C) 2026 Denes Tornyi
rem
rem Installs the test-signed WinBtrfs next to this script.
setlocal EnableExtensions DisableDelayedExpansion

set "SELF_BAT=%~f0"
set "SELF_ARGS="
set "SRC_DIR=%~dp0"
set "ELEVATED="
set "LINUX_UID="
set "FILE_MODE="
set "DIR_MODE="
set "ALLOW_REMOVABLE="
set "USER_SID="
:next_arg
if "%~1"=="" goto args_done
if /I "%~1"=="--elevated" (
    set "ELEVATED=1"
) else if /I "%~1"=="--uid" (
    set "LINUX_UID=%~2"
    set "SELF_ARGS=%SELF_ARGS% --uid %~2"
    shift
) else if /I "%~1"=="--file-mode" (
    set "FILE_MODE=%~2"
    set "SELF_ARGS=%SELF_ARGS% --file-mode %~2"
    shift
) else if /I "%~1"=="--dir-mode" (
    set "DIR_MODE=%~2"
    set "SELF_ARGS=%SELF_ARGS% --dir-mode %~2"
    shift
) else if /I "%~1"=="--allow-removable" (
    set "ALLOW_REMOVABLE=1"
    set "SELF_ARGS=%SELF_ARGS% --allow-removable"
) else if /I "%~1"=="--no-removable" (
    set "ALLOW_REMOVABLE=0"
    set "SELF_ARGS=%SELF_ARGS% --no-removable"
) else if /I "%~1"=="--sid" (
    set "USER_SID=%~2"
    shift
) else (
    echo Usage: install.bat [--uid N] [--file-mode MODE] [--dir-mode MODE] [--allow-removable ^| --no-removable]
    echo   --uid N             the Linux user and group that own the files you create
    echo   --file-mode MODE    the permissions of new files, as chmod takes them ^(644^)
    echo   --dir-mode MODE     the permissions of new folders ^(755^)
    echo   --allow-removable   mount USB and other removable disks, too
    echo   --no-removable      leave them alone
    echo What is left out is asked for.
    exit /b 1
)
shift
goto next_arg
:args_done

rem the SID of the user running this, which isn't always the user that approves the UAC prompt
if not defined USER_SID for /f %%S in ('powershell -NoProfile -Command "[Security.Principal.WindowsIdentity]::GetCurrent().User.Value"') do set "USER_SID=%%S"
if not defined USER_SID (
    echo Error: no SID for the current user.
    exit /b 1
)
set "SELF_ARGS=%SELF_ARGS% --sid %USER_SID%"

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

call :install
set "RC=%errorlevel%"
rem otherwise the window opened by UAC would close at the end
if defined ELEVATED pause
exit /b %RC%

:install
set "ROOT_DIR=%SystemDrive%\opt\volume-drivers"
set "INSTALL_DIR=%ROOT_DIR%\winbtrfs"
set "BIN_DIR=%INSTALL_DIR%\bin"
set "DRIVER_FILES=btrfs.inf btrfs-vol.inf btrfs.sys shellbtrfs.dll ubtrfs.dll"
set "SERVICE=HKLM\SYSTEM\CurrentControlSet\Services\btrfs"

for %%F in (%DRIVER_FILES% btrfs.exe mkbtrfs.exe uninstall.bat) do (
    if not exist "%SRC_DIR%%%F" (
        echo Error: missing "%SRC_DIR%%%F"
        exit /b 1
    )
)

rem The driver has been uninstalled but is still running. Without this, the new files would be
rem removed along with the old service.
sc config btrfs start= system >nul 2>&1
if errorlevel 1072 if not errorlevel 1073 (
    echo Error: WinBtrfs was uninstalled, but is only removed at the next restart.
    echo Restart Windows, then run install.bat again.
    exit /b 1
)

rem defaults, used if the user presses Enter
set "DEFAULT_UID=1000"
set /a "DEFAULT_FILE_MODE=0644, DEFAULT_DIR_MODE=0755"
set "DEFAULT_REMOVABLE=0"
sc query btrfs >nul 2>&1 && set "DEFAULT_REMOVABLE=1"
call :reg_dword DEFAULT_UID "%SERVICE%\Mappings" %USER_SID%
call :reg_dword DEFAULT_FILE_MODE "%SERVICE%" DefaultFileMode
call :reg_dword DEFAULT_DIR_MODE "%SERVICE%" DefaultDirMode
call :reg_dword DEFAULT_REMOVABLE "%SERVICE%" AllowRemovable
rem -1 means that new files inherit their permissions from the parent directory. This is the
rem driver's default.
if %DEFAULT_FILE_MODE% LSS 0 set /a "DEFAULT_FILE_MODE=0644"
if %DEFAULT_DIR_MODE% LSS 0 set /a "DEFAULT_DIR_MODE=0755"
call :ask_uid %DEFAULT_UID% btrfs || exit /b 1
call :ask_mode FILE_MODE %DEFAULT_FILE_MODE% files || exit /b 1
call :ask_mode DIR_MODE %DEFAULT_DIR_MODE% folders || exit /b 1
call :ask_removable %DEFAULT_REMOVABLE%
set /a "FILE_MODE=0%FILE_MODE%, DIR_MODE=0%DIR_MODE%"
call :test_signing || exit /b 1

echo Installing WinBtrfs files to %INSTALL_DIR%...
if not exist "%ROOT_DIR%" mkdir "%ROOT_DIR%"
call :lock_dir "%ROOT_DIR%" || exit /b 1
if not exist "%BIN_DIR%" mkdir "%BIN_DIR%"
if not exist "%BIN_DIR%" exit /b 1
for %%F in (btrfs.exe mkbtrfs.exe) do copy /Y "%SRC_DIR%%%F" "%BIN_DIR%\%%F" >nul || exit /b 1
if /I not "%SRC_DIR%"=="%INSTALL_DIR%\" (
    for %%F in (%DRIVER_FILES% uninstall.bat) do copy /Y "%SRC_DIR%%%F" "%INSTALL_DIR%\%%F" >nul || exit /b 1
)
call :install_driver || exit /b 1

rem the user, and Administrators, as they own whatever elevated programs create
for %%K in (Mappings GroupMappings) do for %%S in (%USER_SID% S-1-5-32-544) do (
    reg add "%SERVICE%\%%K" /v %%S /t REG_DWORD /d %LINUX_UID% /f >nul || exit /b 1
)
rem This is the driver's default for Users, but it only adds it if GroupMappings doesn't exist.
reg add "%SERVICE%\GroupMappings" /v S-1-5-32-545 /t REG_DWORD /d 100 /f >nul || exit /b 1

reg add "%SERVICE%" /v DefaultFileMode /t REG_DWORD /d %FILE_MODE% /f >nul || exit /b 1
reg add "%SERVICE%" /v DefaultDirMode /t REG_DWORD /d %DIR_MODE% /f >nul || exit /b 1
reg add "%SERVICE%" /v AllowRemovable /t REG_DWORD /d %ALLOW_REMOVABLE% /f >nul || exit /b 1

call :remove_old
echo Checking system PATH...
rem Other programs' entries stay as they are, such as those with %%SystemRoot%% in them. Deleting a variable
rem that doesn't exist only tells the running programs about the change.
powershell -NoProfile -Command ^
    "$ErrorActionPreference = 'Stop'; $dir = $env:BIN_DIR;" ^
    "$key = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey('SYSTEM\CurrentControlSet\Control\Session Manager\Environment', $true);" ^
    "$cur = [string]$key.GetValue('Path', '', 'DoNotExpandEnvironmentNames'); if (-not $cur) { throw 'the system PATH is empty' };" ^
    "$parts = @($cur -split ';' | Where-Object { $_ -ne '' });" ^
    "$new = $parts; if (-not (Test-Path -LiteralPath $env:OLD_DIR)) { $new = @($new | Where-Object { $_.TrimEnd('\') -ine $env:OLD_DIR }) };" ^
    "if (@($new | ForEach-Object { $_.TrimEnd('\') }) -notcontains $dir) { $new = $new + $dir };" ^
    "if (Compare-Object $parts $new) { $key.SetValue('Path', ($new -join ';'), 'ExpandString'); [Environment]::SetEnvironmentVariable('VolumeDriversPath', $null, 'Machine'); Write-Host 'Changed the system PATH.' }"
if errorlevel 1 exit /b 1

call :check_hibernation "Btrfs volumes are read-only"
echo WinBtrfs installation complete. Restart Windows to start the driver.
echo To remove it: %INSTALL_DIR%\uninstall.bat
exit /b 0

rem After hibernation, Windows would carry on with outdated data if Linux had changed the volume in
rem the meantime. See src\power.c.
:check_hibernation
reg query "HKLM\SYSTEM\CurrentControlSet\Control\Power" /v HibernateEnabled 2>nul | findstr /C:"0x1" >nul
if not errorlevel 1 (
    echo Warning: hibernation is on: %~1.
    echo Turn it off, and fast startup with it: powercfg /h off
)
exit /b 0

rem Installs the driver from INSTALL_DIR, which only administrators can write to.
:install_driver
rem Windows only accepts the driver for the volume devices (btrfs-vol.inf) if its catalog is signed
rem by a trusted certificate. Create one here, and delete its private key once the catalog has been
rem signed.
echo Signing the driver package...
powershell -NoProfile -Command ^
    "$ErrorActionPreference = 'Stop'; $dir = $env:INSTALL_DIR; $subject = 'CN=WinBtrfs on ' + $env:COMPUTERNAME;" ^
    "$tmp = Join-Path $env:TEMP ('btrfs-' + [guid]::NewGuid() + '.cat'); $cat = Join-Path $dir 'btrfs.cat';" ^
    "if (Test-Path $cat) { Remove-Item $cat };" ^
    "New-FileCatalog -Path @(-split $env:DRIVER_FILES | ForEach-Object { Join-Path $dir $_ }) -CatalogFilePath $tmp -CatalogVersion 2.0 | Out-Null;" ^
    "foreach ($s in 'My', 'Root', 'TrustedPublisher') { Get-ChildItem ('Cert:\LocalMachine\' + $s) | Where-Object { $_.Subject -eq $subject } | Remove-Item };" ^
    "$c = New-SelfSignedCertificate -Type CodeSigningCert -Subject $subject -CertStoreLocation Cert:\LocalMachine\My -KeyExportPolicy NonExportable -NotAfter (Get-Date).AddYears(10);" ^
    "try { foreach ($s in 'Root', 'TrustedPublisher') { $st = New-Object Security.Cryptography.X509Certificates.X509Store $s, 'LocalMachine'; $st.Open('ReadWrite'); $st.Add((New-Object Security.Cryptography.X509Certificates.X509Certificate2 (,$c.RawData))); $st.Close() };" ^
    "  $r = Set-AuthenticodeSignature $tmp $c -HashAlgorithm SHA256; if ($r.Status -ne 'Valid') { throw $r.StatusMessage }" ^
    "} finally { Remove-Item ('Cert:\LocalMachine\My\' + $c.Thumbprint) -DeleteKey };" ^
    "Move-Item $tmp $cat"
if errorlevel 1 (
    echo Error: signing the driver package failed.
    exit /b 1
)

echo Installing WinBtrfs driver via INF...
rem This is left over from uninstall.bat if no administrator has logged on since. It would remove
rem the device at the next logon.
reg delete "HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\RunOnce" /v WinBtrfs /f >nul 2>&1
pnputil /add-driver "%INSTALL_DIR%\btrfs-vol.inf" >nul
if errorlevel 1 (
    echo Error: Windows refused btrfs-vol.inf.
    exit /b 1
)
rem Remove these lines, as otherwise Windows would treat this as a device driver and ask for a
rem restart.
findstr /V /B "Class CatalogFile" "%INSTALL_DIR%\btrfs.inf" > "%INSTALL_DIR%\btrfs-setup.inf" || exit /b 1
rem Don't put quotes around the path. InstallHinfSection would then do nothing, without giving an
rem error.
rundll32.exe setupapi.dll,InstallHinfSection DefaultInstall.NTamd64 128 %INSTALL_DIR%\btrfs-setup.inf
del /F /Q "%INSTALL_DIR%\btrfs-setup.inf" >nul 2>&1

sc query btrfs >nul 2>&1
if errorlevel 1 (
    echo Error: installing btrfs.inf did not register the btrfs service.
    exit /b 1
)
for %%F in (drivers\btrfs.sys shellbtrfs.dll ubtrfs.dll) do (
    if not exist "%SystemRoot%\System32\%%F" (
        echo Error: installing btrfs.inf did not copy %%F.
        exit /b 1
    )
)
exit /b 0

rem Versions before this one were installed in C:\opt\bin, all drivers together.
:remove_old
set "OLD_DIR=%SystemDrive%\opt\bin"
for %%F in (btrfs.exe uninstall-winbtrfs.bat) do if exist "%OLD_DIR%\%%F" (
    del /F /Q "%OLD_DIR%\%%F" >nul 2>&1
    if exist "%OLD_DIR%\%%F" echo Warning: "%OLD_DIR%\%%F" is in use. Delete it, it's from an older version.
)
if not exist "%OLD_DIR%\uninstall-win*.bat" del /F /Q "%OLD_DIR%\uninstall-volume-drivers.bat" >nul 2>&1
rem this only removes it if it's empty
rmdir "%OLD_DIR%" >nul 2>&1
call :remove_dir "%SystemDrive%\opt\winbtrfs\amd64" btrfs.sys shellbtrfs.dll ubtrfs.dll mkbtrfs.exe
call :remove_dir "%SystemDrive%\opt\winbtrfs" btrfs.inf btrfs-vol.inf btrfs.cat uninstall.bat
rem It was in System32, which comes first in the PATH. It belongs to TrustedInstaller there.
set "OLD_MKBTRFS=%SystemRoot%\System32\mkbtrfs.exe"
if exist "%OLD_MKBTRFS%" (
    takeown /A /F "%OLD_MKBTRFS%" >nul 2>&1
    icacls "%OLD_MKBTRFS%" /grant *S-1-5-32-544:F >nul 2>&1
    del /F /Q "%OLD_MKBTRFS%" >nul 2>&1
    if exist "%OLD_MKBTRFS%" echo Warning: "%OLD_MKBTRFS%" is in use. Delete it, it's from an older version.
)
exit /b 0

rem Removes the directory %1 along with the files listed after it, unless it contains anything else.
:remove_dir
set "THIS_DIR=%~1"
if not exist "%THIS_DIR%" exit /b 0
:remove_next
shift
if not "%~1"=="" (
    if exist "%THIS_DIR%\%~1" del /F /Q "%THIS_DIR%\%~1" >nul 2>&1
    goto remove_next
)
rmdir "%THIS_DIR%" >nul 2>&1
exit /b 0

rem Asks for LINUX_UID. %1 is the default.
:ask_uid
if not defined LINUX_UID (
    echo Files created on %~2 will belong to a Linux user, with permissions as on Linux.
    set /p "LINUX_UID=Linux user id [%~1]: "
    echo.
)
if not defined LINUX_UID set "LINUX_UID=%~1"
set LINUX_UID | findstr /R /X /C:"LINUX_UID=0" /C:"LINUX_UID=[1-9][0-9]*" >nul
if errorlevel 1 (
    echo Error: not a Linux user id.
    exit /b 1
)
exit /b 0

rem Asks for %1, the permissions for new %3, in octal as for chmod. %2 is the default.
:ask_mode
set /a "MODE=((%~2>>6)&7)*100+((%~2>>3)&7)*10+(%~2&7)"
set "MODE=00%MODE%"
set "MODE=%MODE:~-3%"
if not defined %~1 (
    set /p "%~1=Permissions of new %~3 [%MODE%]: "
    echo.
)
if not defined %~1 set "%~1=%MODE%"
set %~1 | findstr /R /X /C:"%~1=[0-7][0-7][0-7]" /C:"%~1=0[0-7][0-7][0-7]" >nul
if errorlevel 1 (
    echo Error: not permissions as chmod takes them ^(such as %MODE%^).
    exit /b 1
)
exit /b 0

rem Asks whether to set ALLOW_REMOVABLE to 1 or 0. %1 is the default.
:ask_removable
if defined ALLOW_REMOVABLE exit /b 0
set "ALLOW_REMOVABLE=%~1"
set "ANSWER="
echo USB and other removable disks can lose data if they are pulled out without being removed safely.
if "%~1"=="1" (set /p "ANSWER=Mount them, too? [Y/n]: ") else set /p "ANSWER=Mount them, too? [y/N]: "
echo.
if not defined ANSWER exit /b 0
set ANSWER | findstr /I /R /X /C:"ANSWER=y" /C:"ANSWER=yes" >nul && set "ALLOW_REMOVABLE=1"
set ANSWER | findstr /I /R /X /C:"ANSWER=n" /C:"ANSWER=no" >nul && set "ALLOW_REMOVABLE=0"
exit /b 0

rem Sets %1 to the DWORD value %3 of the registry key %2, if it exists.
:reg_dword
for /f "tokens=3" %%V in ('reg query "%~2" /v "%~3" 2^>nul ^| findstr /C:"REG_DWORD"') do set /a "%~1=%%V"
exit /b 0

rem Allows only administrators to change the contents of %1. Elevated programs use the driver
rem package and the uninstaller in there. By default every user can write to a directory created in
rem C:\, or rename its parent. The parent keeps the permissions that it passes on to other
rem directories, but users lose the right to rename them.
:lock_dir
for %%P in ("%~1\..") do set "LOCK_PARENT=%%~fP"
set "LOCK_DIR=%~1"
powershell -NoProfile -Command ^
    "$d = $env:LOCK_DIR; $p = $env:LOCK_PARENT; $sid = [Security.Principal.SecurityIdentifier];" ^
    "$ok = @('S-1-5-18', 'S-1-5-32-544', 'S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464');" ^
    "try { $ok += @(Get-LocalGroupMember -SID S-1-5-32-544 -ErrorAction Stop | ForEach-Object { $_.SID.Value }) } catch { };" ^
    "foreach ($f in $p, $d) { if ((Get-Item -LiteralPath $f -Force).Attributes -band [IO.FileAttributes]::ReparsePoint) { Write-Host ('Error: ' + $f + ' is a link, not a folder.'); exit 1 } };" ^
    "$bad = @(Get-ChildItem -LiteralPath $d -Recurse -Force | Where-Object { $o = $null; try { $o = (Get-Acl -LiteralPath $_.FullName).GetOwner($sid).Value } catch { }; ($_.Attributes -band [IO.FileAttributes]::ReparsePoint) -or $ok -notcontains $o } | ForEach-Object FullName);" ^
    "if ($bad) { Write-Host 'Error: an administrator did not put these here; programs that run as administrator could load them:'; $bad | ForEach-Object { Write-Host ('  ' + $_) }; Write-Host 'Check and remove them, then run install.bat again.'; exit 1 }"
if errorlevel 1 exit /b 1
icacls "%LOCK_PARENT%" /setowner *S-1-5-32-544 /Q >nul || exit /b 1
icacls "%LOCK_PARENT%" /inheritance:r /grant:r *S-1-5-18:(OI)(CI)F *S-1-5-32-544:(OI)(CI)F *S-1-5-32-545:(OI)(CI)RX *S-1-5-11:(OI)(CI)(IO)M *S-1-3-0:(OI)(CI)(IO)F /Q >nul || exit /b 1
icacls "%LOCK_DIR%" /setowner *S-1-5-32-544 /T /C /Q >nul || exit /b 1
icacls "%LOCK_DIR%" /inheritance:r /grant:r *S-1-5-18:(OI)(CI)F *S-1-5-32-544:(OI)(CI)F *S-1-5-32-545:(OI)(CI)RX /Q >nul || exit /b 1
rem make everything in it inherit these permissions, this fails harmlessly if it's empty
icacls "%LOCK_DIR%\*" /reset /T /C /Q >nul 2>&1
exit /b 0

rem Sets RESTART if test signing isn't active yet.
:test_signing
set "RESTART="
reg query "HKLM\SYSTEM\CurrentControlSet\Control" /v SystemStartOptions 2>nul | findstr /I /C:"TESTSIGNING" >nul
if errorlevel 1 set "RESTART=1"
if defined RESTART (
    rem 0 means that protection is on, and -1 that it's off. "if errorlevel" treats -1 as success.
    manage-bde -status %SystemDrive% -protectionaserrorlevel >nul 2>&1 && (
        echo Error: BitLocker protects %SystemDrive% and would ask for its recovery key after this change.
        echo Suspend it until the next restart, then run install.bat again:
        echo   manage-bde -protectors -disable %SystemDrive%
        exit /b 1
    )
)
bcdedit /set testsigning on >nul 2>&1
if errorlevel 1 (
    echo Error: Windows refused to turn on test signing.
    echo Turn off Secure Boot in the firmware settings, then run install.bat again.
    exit /b 1
)
if defined RESTART echo Turned on test signing.
exit /b 0
