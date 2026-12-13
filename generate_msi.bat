@echo off
setlocal EnableExtensions

set "SCRIPT_DIR=%~dp0"
set "PS_SCRIPT=%SCRIPT_DIR%generate_msi.ps1"

if not exist "%PS_SCRIPT%" (
    echo [ERROR] Could not find "%PS_SCRIPT%"
    exit /b 1
)

where powershell.exe >nul 2>&1
if errorlevel 1 (
    echo [ERROR] powershell.exe was not found in PATH.
    exit /b 1
)

set "EMPTY_READS=0"
if "%~1"=="" goto MENU

rem -------------------------------------------------------------------------
rem Non-Interactive CLI Dispatch (CI/CD & Automation)
rem -------------------------------------------------------------------------
set "CLI_ARG=%~1"

if /I "%CLI_ARG%"=="--help" goto SHOW_HELP
if /I "%CLI_ARG%"=="-h" goto SHOW_HELP
if "%CLI_ARG%"=="/?" goto SHOW_HELP

if /I "%CLI_ARG%"=="--build" goto CLI_BUILD
if /I "%CLI_ARG%"=="--clean-installer" goto CLI_CLEAN_INSTALLER
if /I "%CLI_ARG%"=="--clean-dependencies" goto CLI_CLEAN_DEPS
if /I "%CLI_ARG%"=="--rebuild" goto CLI_REBUILD
if /I "%CLI_ARG%"=="--validate" goto CLI_VALIDATE

rem Reject unknown --flags cleanly; allow PowerShell -Param pass-through
if "%CLI_ARG:~0,2%"=="--" (
    call :PRINT_COLOR Red "[ERROR] Unknown command-line option: %CLI_ARG%"
    echo.
    goto SHOW_HELP_ERR
)

call :RUN_PS %*
exit /b %ERRORLEVEL%

:CLI_BUILD
shift
call :RUN_PS -Action Build -SkipClean %1 %2 %3 %4 %5 %6 %7 %8 %9
exit /b %ERRORLEVEL%

:CLI_CLEAN_INSTALLER
shift
call :RUN_PS -Action CleanInstaller %1 %2 %3 %4 %5 %6 %7 %8 %9
exit /b %ERRORLEVEL%

:CLI_CLEAN_DEPS
shift
call :RUN_PS -Action CleanDependencies %1 %2 %3 %4 %5 %6 %7 %8 %9
exit /b %ERRORLEVEL%

:CLI_REBUILD
shift
call :RUN_PS -Action Rebuild %1 %2 %3 %4 %5 %6 %7 %8 %9
exit /b %ERRORLEVEL%

:CLI_VALIDATE
shift
call :RUN_PS -Action Validate %1 %2 %3 %4 %5 %6 %7 %8 %9
exit /b %ERRORLEVEL%

rem -------------------------------------------------------------------------
rem Interactive Menu
rem -------------------------------------------------------------------------
set "EMPTY_READS=0"

:MENU
cls
echo ================================================
echo        NaikAVPlayer MSI Installer Generator
echo ================================================
echo.
echo  [1] Create MSI Installer
echo  [2] Clean Previously Generated Installers
echo  [3] Clean Build Artifacts and Dependencies
echo  [4] Clean All and Create Fresh MSI Installer
echo  [5] Validate Build Environment and Dependencies
echo  [6] Exit
echo.
echo ================================================
set "CHOICE="
set /p "CHOICE= Enter your choice: "
if defined CHOICE set "CHOICE=%CHOICE: =%"
if not "%CHOICE%"=="" (
    set "EMPTY_READS=0"
    goto DISPATCH_CHOICE
)
set /a "EMPTY_READS+=1"
if %EMPTY_READS% GEQ 3 goto OPT_EXIT
:DISPATCH_CHOICE

if "%CHOICE%"=="1" goto OPT_BUILD
if "%CHOICE%"=="2" goto OPT_CLEAN_INSTALLER
if "%CHOICE%"=="3" goto OPT_CLEAN_DEPS
if "%CHOICE%"=="4" goto OPT_REBUILD
if "%CHOICE%"=="5" goto OPT_VALIDATE
if "%CHOICE%"=="6" goto OPT_EXIT

echo.
call :PRINT_COLOR Yellow "[WARN] Invalid selection '%CHOICE%'. Please enter a number from 1 to 6."
echo.
call :PAUSE_MENU
goto MENU

:OPT_BUILD
echo.
call :PRINT_COLOR Cyan "==> [1] Creating MSI Installer (reusing valid build artifacts)..."
call :RUN_PS -Action Build -SkipClean
call :REPORT_RESULT %ERRORLEVEL% "Create MSI Installer"
call :PAUSE_MENU
goto MENU

:OPT_CLEAN_INSTALLER
echo.
call :PRINT_COLOR Yellow "This will delete previously generated MSI installers, checksums, staging files, and installer logs."
call :CONFIRM "Proceed with cleaning previously generated installers? [y/N]: "
if errorlevel 1 (
    call :PRINT_COLOR Yellow "Operation cancelled. No files were deleted."
    echo.
    call :PAUSE_MENU
    goto MENU
)
call :PRINT_COLOR Cyan "==> [2] Cleaning previously generated installers..."
call :RUN_PS -Action CleanInstaller
call :REPORT_RESULT %ERRORLEVEL% "Clean Previously Generated Installers"
call :PAUSE_MENU
goto MENU

:OPT_CLEAN_DEPS
echo.
call :PRINT_COLOR Yellow "This will delete generated build directories (build-msi, build*), downloaded thirdparty FFmpeg, and .tools cache."
call :PRINT_COLOR Yellow "Source code, assets, licenses, and existing installers in dist\installer will be preserved."
call :CONFIRM "Proceed with cleaning build artifacts and dependencies? [y/N]: "
if errorlevel 1 (
    call :PRINT_COLOR Yellow "Operation cancelled. No files were deleted."
    echo.
    call :PAUSE_MENU
    goto MENU
)
call :PRINT_COLOR Cyan "==> [3] Cleaning build artifacts and dependencies..."
call :RUN_PS -Action CleanDependencies
call :REPORT_RESULT %ERRORLEVEL% "Clean Build Artifacts and Dependencies"
call :PAUSE_MENU
goto MENU

:OPT_REBUILD
echo.
call :PRINT_COLOR Yellow "This will delete ALL generated installers, build artifacts, and downloaded dependencies, then rebuild from scratch."
call :CONFIRM "Proceed with full clean and fresh MSI rebuild? [y/N]: "
if errorlevel 1 (
    call :PRINT_COLOR Yellow "Operation cancelled. No files were deleted."
    echo.
    call :PAUSE_MENU
    goto MENU
)
call :PRINT_COLOR Cyan "==> [4] Cleaning all artifacts and creating fresh MSI installer..."
call :RUN_PS -Action Rebuild
call :REPORT_RESULT %ERRORLEVEL% "Clean All and Create Fresh MSI Installer"
call :PAUSE_MENU
goto MENU

:OPT_VALIDATE
echo.
call :PRINT_COLOR Cyan "==> [5] Validating build environment and dependencies..."
call :RUN_PS -Action Validate
call :REPORT_RESULT %ERRORLEVEL% "Validate Build Environment and Dependencies"
call :PAUSE_MENU
goto MENU

:OPT_EXIT
echo.
call :PRINT_COLOR Green "Exiting NaikAVPlayer MSI Installer Generator."
exit /b 0

rem -------------------------------------------------------------------------
rem Help Output
rem -------------------------------------------------------------------------
:SHOW_HELP
call :PRINT_USAGE
exit /b 0

:SHOW_HELP_ERR
call :PRINT_USAGE
exit /b 1

:PRINT_USAGE
echo NaikAVPlayer MSI Installer Generator
echo.
echo Usage:
echo   generate_msi.bat                       Launch interactive menu
echo   generate_msi.bat --build               Create MSI installer (reuse valid build artifacts)
echo   generate_msi.bat --clean-installer     Clean previously generated installers and logs
echo   generate_msi.bat --clean-dependencies  Clean build artifacts and downloaded dependencies
echo   generate_msi.bat --rebuild             Clean all artifacts/deps and build fresh MSI installer
echo   generate_msi.bat --validate            Validate build environment and dependencies
echo   generate_msi.bat --help                Show this help message
echo.
echo PowerShell Parameters (pass-through):
echo   generate_msi.bat --build -RunTests -VersionOverride 1.0.1
echo   generate_msi.bat -CleanInstallerArtifacts -SkipBuild
exit /b 0

rem -------------------------------------------------------------------------
rem Subroutines
rem -------------------------------------------------------------------------
:RUN_PS
powershell.exe -NoLogo -NoProfile -ExecutionPolicy Bypass -File "%PS_SCRIPT%" %*
exit /b %ERRORLEVEL%

:CONFIRM
set "ANS="
set /p "ANS=%~1"
if defined ANS set "ANS=%ANS: =%"
if /I "%ANS%"=="y" exit /b 0
if /I "%ANS%"=="yes" exit /b 0
exit /b 1

:PRINT_COLOR
set "PC_COLOR=%~1"
set "PC_MSG=%~2"
powershell.exe -NoLogo -NoProfile -Command "Write-Host ($env:PC_MSG) -ForegroundColor ($env:PC_COLOR)" <nul
exit /b 0

:PAUSE_MENU
powershell.exe -NoLogo -NoProfile -Command "if (-not [Console]::IsInputRedirected) { Write-Host 'Press any key to return to the main menu...' -ForegroundColor DarkGray; $null = [Console]::ReadKey($true) }" <nul
exit /b 0

:REPORT_RESULT
set "OP_CODE=%~1"
set "OP_NAME=%~2"
echo.
if "%OP_CODE%"=="0" (
    call :PRINT_COLOR Green "[SUCCESS] %OP_NAME% completed successfully."
) else (
    call :PRINT_COLOR Red "[FAILED] %OP_NAME% failed with exit code %OP_CODE%."
)
echo.
exit /b %OP_CODE%
