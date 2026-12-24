<#
.SYNOPSIS
    Automated Release build, cleanup, validation, and Windows MSI installer generator for NaikAVPlayer.

.DESCRIPTION
    Supports building, rebuilding, cleaning installer/build/dependency artifacts,
    and validating the Windows build & WiX packaging environment.

.EXAMPLE
    .\generate_msi.ps1

.EXAMPLE
    .\generate_msi.ps1 -Action Validate

.EXAMPLE
    .\generate_msi.ps1 -Action Build -SkipClean

.EXAMPLE
    .\generate_msi.ps1 -Action Rebuild -RunTests
#>
[CmdletBinding()]
param(
    [ValidateSet("Build", "CleanInstaller", "CleanDependencies", "Rebuild", "Validate")]
    [string]$Action = "Build",

    [ValidateSet("x64")]
    [string]$Architecture = "x64",

    [string]$VersionOverride = "",

    [switch]$SkipClean,
    [switch]$SkipBuild,
    [switch]$RunTests,

    [Alias("CleanDist")]
    [switch]$CleanInstallerArtifacts,

    [Alias("Clean")]
    [switch]$CleanOnly,

    [switch]$CleanTools,
    [switch]$Offline,

    [switch]$Sign,
    [string]$CertThumbprint = $env:NAIKAV_SIGN_THUMBPRINT,
    [string]$CertPfx = $env:NAIKAV_SIGN_PFX,
    [string]$CertPassword = $env:NAIKAV_SIGN_PASSWORD,
    [string]$TimestampUrl = "https://timestamp.digicert.com",

    [string]$OutputDir = "dist\installer"
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

$Stopwatch = [System.Diagnostics.Stopwatch]::StartNew()

# ---------------------------------------------------------------------------
# Paths & Logging Helpers
# ---------------------------------------------------------------------------
$RepoRoot     = $PSScriptRoot
$BuildDir     = Join-Path $RepoRoot "build-msi"
$StagingDir   = Join-Path $RepoRoot "installer\staging"
$WixSource    = Join-Path $RepoRoot "installer\Package.wxs"
$WixCustomUi  = Join-Path $RepoRoot "installer\CustomUI.wxs"
$WixAssetsDir = Join-Path $RepoRoot "installer\assets"
$AppIconPath  = Join-Path $RepoRoot "assets\app_icon.ico"
$LocalWixDir  = Join-Path $RepoRoot ".tools\wix"
$ToolsRoot    = Join-Path $RepoRoot ".tools"
$ThirdPartyDir = Join-Path $RepoRoot "thirdparty"
$DistDir      = if ([System.IO.Path]::IsPathRooted($OutputDir)) { $OutputDir } else { Join-Path $RepoRoot $OutputDir }
$LogFile      = Join-Path $DistDir "build_and_packaging.log"
$Script:EnableFileLogging = $false

function Format-Duration {
    param([TimeSpan]$Elapsed)
    if ($Elapsed.TotalMinutes -ge 1) {
        $secs = $Elapsed.Seconds + ($Elapsed.Milliseconds / 1000.0)
        return ("{0}m {1:0.00}s" -f [int][Math]::Floor($Elapsed.TotalMinutes), $secs)
    }
    return ("{0:0.00}s" -f $Elapsed.TotalSeconds)
}

function Write-Log {
    param(
        [Parameter(Mandatory = $true)][string]$Message,
        [ValidateSet("INFO", "OK", "WARN", "ERROR", "STEP")][string]$Level = "INFO"
    )
    $ts = Get-Date -Format "yyyy-MM-dd HH:mm:ss"
    $line = "[$ts] [$Level] $Message"
    if ($Script:EnableFileLogging -and (Test-Path (Split-Path $LogFile -Parent))) {
        Add-Content -Path $LogFile -Value $line -Encoding UTF8
    }
    switch ($Level) {
        "STEP"  { Write-Host "`n==> $Message" -ForegroundColor Cyan }
        "OK"    { Write-Host "    [OK] $Message" -ForegroundColor Green }
        "WARN"  { Write-Host "    [WARN] $Message" -ForegroundColor Yellow }
        "ERROR" { Write-Host "    [ERROR] $Message" -ForegroundColor Red }
        default { Write-Host "    $Message" }
    }
}

function Invoke-LoggedCommand {
    param(
        [Parameter(Mandatory = $true)][string]$FilePath,
        [Parameter(Mandatory = $true)][string[]]$Arguments,
        [string]$WorkingDirectory = $RepoRoot,
        [string]$Description = ""
    )
    if ($Description) {
        Write-Log $Description
    }
    $sanitizedArgs = [System.Collections.Generic.List[string]]::new()
    for ($idx = 0; $idx -lt $Arguments.Count; $idx++) {
        $arg = $Arguments[$idx]
        $sanitizedArgs.Add($arg)
        if ($arg -eq "/p" -and ($idx + 1) -lt $Arguments.Count) {
            $sanitizedArgs.Add("***REDACTED***")
            $idx++
        }
    }
    Write-Log ("CMD: `"$FilePath`" " + ($sanitizedArgs -join " "))
    $prevPref = $ErrorActionPreference
    $ErrorActionPreference = "Continue"
    Push-Location $WorkingDirectory
    try {
        $output = & $FilePath @Arguments 2>&1
        $exitCode = $LASTEXITCODE
    } finally {
        Pop-Location
        $ErrorActionPreference = $prevPref
    }
    foreach ($line in $output) {
        $text = "$line"
        if ($Script:EnableFileLogging -and (Test-Path (Split-Path $LogFile -Parent))) {
            Add-Content -Path $LogFile -Value "    $text" -Encoding UTF8
        }
        Write-Host "    $text"
    }
    if ($exitCode -ne 0) {
        throw "Command failed with exit code ${exitCode}: $FilePath $($sanitizedArgs -join ' ')"
    }
}

function Remove-DirectorySafely {
    param(
        [Parameter(Mandatory = $true)][string]$Path,
        [string]$Description = $Path
    )
    if (-not (Test-Path $Path)) {
        return
    }
    Write-Log "Removing $Description ($Path)..."
    try {
        Remove-Item -Recurse -Force $Path -ErrorAction Stop
        Write-Log "Removed $Description." "OK"
    } catch {
        Write-Log "Could not remove all items in $Path ($($_.Exception.Message)); cleaning unlocked items..." "WARN"
        Get-ChildItem -Path $Path -Recurse -Force -ErrorAction SilentlyContinue |
            Sort-Object { $_.FullName.Length } -Descending |
            ForEach-Object {
                try { Remove-Item -Force -Recurse $_.FullName -ErrorAction Stop } catch {}
            }
    }
}

function Clear-InstallerArtifacts {
    param(
        [string]$TargetDistDir,
        [bool]$IncludeLog = $true
    )
    $removedAny = $false
    if (Test-Path $TargetDistDir) {
        $patterns = @("*.msi", "*.msi.sha256", "*.wixpdb")
        if ($IncludeLog) { $patterns += "build_and_packaging.log" }
        foreach ($pat in $patterns) {
            Get-ChildItem -Path $TargetDistDir -Filter $pat -File -ErrorAction SilentlyContinue | ForEach-Object {
                Write-Log "Removing installer artifact: $($_.FullName)"
                Remove-Item -Force $_.FullName
                $removedAny = $true
            }
        }
    }

    # Remove temporary packaging staging & WiX intermediates while retaining build artifacts
    if (Test-Path $StagingDir) {
        Remove-DirectorySafely -Path $StagingDir -Description "installer staging directory"
        $removedAny = $true
    }
    $wixTmp = Join-Path $BuildDir "wix-tmp"
    if (Test-Path $wixTmp) {
        Remove-DirectorySafely -Path $wixTmp -Description "WiX temporary directory"
        $removedAny = $true
    }
    if (Test-Path $BuildDir) {
        Get-ChildItem -Path $BuildDir -Filter "*.wixpdb" -File -ErrorAction SilentlyContinue | ForEach-Object {
            Write-Log "Removing temporary WiX PDB: $($_.FullName)"
            Remove-Item -Force $_.FullName
            $removedAny = $true
        }
    }
    Get-ChildItem -Path $RepoRoot -Filter "*.wixpdb" -File -ErrorAction SilentlyContinue | ForEach-Object {
        Remove-Item -Force $_.FullName
        $removedAny = $true
    }
    Get-ChildItem -Path $RepoRoot -Filter "*.wixobj" -File -ErrorAction SilentlyContinue | ForEach-Object {
        Remove-Item -Force $_.FullName
        $removedAny = $true
    }
    if (-not $removedAny) {
        Write-Log "No previously generated installer artifacts or packaging temp files found."
    }
}

function Clear-BuildAndDependencies {
    Write-Log "Cleaning generated build artifacts and project dependencies..." "STEP"
    $repoBuildDirs = @($BuildDir, (Join-Path $RepoRoot "build"), $StagingDir)
    Get-ChildItem -Path $RepoRoot -Directory -Filter "build-*" -ErrorAction SilentlyContinue | ForEach-Object {
        if ($repoBuildDirs -notcontains $_.FullName) { $repoBuildDirs += $_.FullName }
    }
    Get-ChildItem -Path $RepoRoot -Directory -Filter "build_*" -ErrorAction SilentlyContinue | ForEach-Object {
        if ($repoBuildDirs -notcontains $_.FullName) { $repoBuildDirs += $_.FullName }
    }
    foreach ($dir in $repoBuildDirs) {
        Remove-DirectorySafely -Path $dir -Description "build/staging directory"
    }

    # Downloaded / locally bootstrapped project dependencies (source/assets/licenses are untouched)
    Remove-DirectorySafely -Path $ThirdPartyDir -Description "downloaded thirdparty dependencies (FFmpeg)"
    Remove-DirectorySafely -Path $ToolsRoot -Description "locally cached packaging tools (.tools)"

    foreach ($ext in @("*.wixpdb", "*.wixobj")) {
        Get-ChildItem -Path $RepoRoot -Filter $ext -File -ErrorAction SilentlyContinue | ForEach-Object {
            Remove-Item -Force $_.FullName -ErrorAction SilentlyContinue
        }
    }
}

function Get-PeImports {
    param(
        [Parameter(Mandatory = $true)][string]$BinaryPath,
        [string]$DumpbinExe = ""
    )
    $imports = [System.Collections.Generic.List[string]]::new()
    if ($DumpbinExe -and (Test-Path $DumpbinExe)) {
        $raw = & $DumpbinExe /NOLOGO /DEPENDENTS $BinaryPath 2>&1
        $inSection = $false
        foreach ($line in $raw) {
            $t = "$line".Trim()
            if ($t -eq "Image has the following dependencies:") {
                $inSection = $true
                continue
            }
            if ($inSection) {
                if ([string]::IsNullOrWhiteSpace($t)) {
                    if ($imports.Count -gt 0) { break }
                    continue
                }
                if ($t -match '^Summary$') { break }
                if ($t -match '^[A-Za-z0-9._+-]+\.dll$') {
                    $imports.Add($t)
                }
            }
        }
        return $imports
    }

    # Pure PowerShell PE32+ import directory fallback
    $bytes = [System.IO.File]::ReadAllBytes($BinaryPath)
    $peOffset = [BitConverter]::ToInt32($bytes, 0x3C)
    $numSections = [BitConverter]::ToUInt16($bytes, $peOffset + 6)
    $optHeaderSize = [BitConverter]::ToUInt16($bytes, $peOffset + 20)
    $optHeaderStart = $peOffset + 24
    $magic = [BitConverter]::ToUInt16($bytes, $optHeaderStart)
    $importDirOffset = if ($magic -eq 0x20B) { $optHeaderStart + 120 } else { $optHeaderStart + 104 }
    $importRva = [BitConverter]::ToUInt32($bytes, $importDirOffset)
    if ($importRva -eq 0) { return $imports }

    $sectionsStart = $optHeaderStart + $optHeaderSize
    $sections = for ($i = 0; $i -lt $numSections; $i++) {
        $off = $sectionsStart + ($i * 40)
        [PSCustomObject]@{
            VirtualSize = [BitConverter]::ToUInt32($bytes, $off + 8)
            VirtualAddr = [BitConverter]::ToUInt32($bytes, $off + 12)
            RawSize     = [BitConverter]::ToUInt32($bytes, $off + 16)
            RawPtr      = [BitConverter]::ToUInt32($bytes, $off + 20)
        }
    }

    function Convert-RvaToRaw([uint32]$rva) {
        foreach ($s in $sections) {
            $span = [Math]::Max($s.VirtualSize, $s.RawSize)
            if ($rva -ge $s.VirtualAddr -and $rva -lt ($s.VirtualAddr + $span)) {
                return ($rva - $s.VirtualAddr + $s.RawPtr)
            }
        }
        return $null
    }

    $descRaw = Convert-RvaToRaw $importRva
    if ($null -eq $descRaw) { return $imports }

    while ($true) {
        $nameRva = [BitConverter]::ToUInt32($bytes, $descRaw + 12)
        if ($nameRva -eq 0) { break }
        $nameRaw = Convert-RvaToRaw $nameRva
        if ($null -ne $nameRaw) {
            $end = $nameRaw
            while ($bytes[$end] -ne 0) { $end++ }
            $dllName = [System.Text.Encoding]::ASCII.GetString($bytes, $nameRaw, $end - $nameRaw)
            $imports.Add($dllName)
        }
        $descRaw += 20
    }
    return $imports
}

function Inspect-BuildEnvironment {
    param(
        [switch]$AllowAutoInstallWix,
        [switch]$ReadOnlyReport
    )
    $issues = [System.Collections.Generic.List[string]]::new()
    $warnings = [System.Collections.Generic.List[string]]::new()

    # Project & installer source files
    if (Test-Path $WixSource) {
        Write-Log "WiX source definition found: $WixSource" "OK"
    } else {
        $msg = "WiX source definition missing: $WixSource"
        Write-Log $msg "ERROR"
        $issues.Add("$msg -> Restore installer\Package.wxs from repository.")
    }
    if (Test-Path $WixCustomUi) {
        Write-Log "WiX UI definition found: $WixCustomUi" "OK"
    } else {
        $msg = "WiX UI definition missing: $WixCustomUi"
        Write-Log $msg "ERROR"
        $issues.Add("$msg -> Restore installer\CustomUI.wxs from repository.")
    }
    foreach ($reqAsset in @("banner.bmp", "dialog.bmp", "License.rtf")) {
        $p = Join-Path $WixAssetsDir $reqAsset
        if (Test-Path $p) {
            Write-Log "Installer UI asset present: installer\assets\$reqAsset" "OK"
        } else {
            $msg = "Required installer asset missing: $p"
            Write-Log $msg "ERROR"
            $issues.Add("$msg -> Restore installer\assets\$reqAsset.")
        }
    }
    if (Test-Path $AppIconPath) {
        Write-Log "Application icon present: assets\app_icon.ico" "OK"
    } else {
        $msg = "Application icon missing: $AppIconPath"
        Write-Log $msg "ERROR"
        $issues.Add("$msg -> Regenerate or restore assets\app_icon.ico.")
    }

    # CMake
    $cmakeExe = $null
    $cmakeCmd = Get-Command cmake -ErrorAction SilentlyContinue
    if ($cmakeCmd) {
        $cmakeExe = $cmakeCmd.Source
        $cmakeVer = (& $cmakeExe --version | Select-Object -First 1)
        Write-Log "CMake: $cmakeExe ($cmakeVer)" "OK"
    } else {
        $msg = "CMake ('cmake.exe') not found in PATH"
        Write-Log $msg "ERROR"
        $issues.Add("$msg -> Install CMake >= 3.16 (winget install Kitware.CMake) and add to PATH.")
    }

    # Git
    $gitCmd = Get-Command git -ErrorAction SilentlyContinue
    if ($gitCmd) {
        Write-Log "Git: $($gitCmd.Source) ($(& $gitCmd.Source --version))" "OK"
    } else {
        $msg = "Git not found in PATH (required by CMake FetchContent when _deps are not cached)"
        Write-Log $msg "WARN"
        $warnings.Add("$msg -> Install Git for Windows (winget install Git.Git).")
    }

    # Visual Studio / MSVC
    $selectedVs = $null
    $cmakeGenerator = $null
    $vswhereExe = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
    if (-not (Test-Path $vswhereExe)) {
        $msg = "Visual Studio locator (vswhere.exe) not found"
        Write-Log $msg "ERROR"
        $issues.Add("$msg -> Install Visual Studio 2022 or Build Tools 2022 with 'Desktop development with C++'.")
    } else {
        $vsInstallsJson = & $vswhereExe -all -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -format json
        $vsInstalls = @($vsInstallsJson | ConvertFrom-Json | ForEach-Object { $_ })
        if ($vsInstalls.Count -eq 0) {
            $msg = "No Visual Studio installation with MSVC C++ $Architecture build tools found"
            Write-Log $msg "ERROR"
            $issues.Add("$msg -> Open Visual Studio Installer and add 'MSVC v143 - VS 2022 C++ x64/x86 build tools'.")
        } else {
            $dev17 = @($vsInstalls | Where-Object { $_.installationVersion -like "17.*" })
            $selectedVs = $dev17 | Where-Object { $_.productId -notlike "*BuildTools*" } | Select-Object -First 1
            if (-not $selectedVs) { $selectedVs = $dev17 | Select-Object -First 1 }
            if ($selectedVs) {
                $cmakeGenerator = "Visual Studio 17 2022"
            } else {
                $dev16 = @($vsInstalls | Where-Object { $_.installationVersion -like "16.*" })
                $selectedVs = $dev16 | Where-Object { $_.productId -notlike "*BuildTools*" } | Select-Object -First 1
                if (-not $selectedVs) { $selectedVs = $dev16 | Select-Object -First 1 }
                if ($selectedVs) {
                    $cmakeGenerator = "Visual Studio 16 2019"
                }
            }
            if ($selectedVs) {
                Write-Log "Visual Studio: $($selectedVs.displayName) ($($selectedVs.installationVersion)) at $($selectedVs.installationPath)" "OK"
            } else {
                $msg = "Unsupported Visual Studio version found (requires VS 2019 or 2022)"
                Write-Log $msg "ERROR"
                $issues.Add("$msg -> Install Visual Studio 2022 with C++ desktop workload.")
            }
        }
    }

    # Windows 10/11 SDK
    $kitsRoot = $null
    $selectedSdkVersion = $null
    foreach ($regPath in @(
        "HKLM:\SOFTWARE\Microsoft\Windows Kits\Installed Roots",
        "HKLM:\SOFTWARE\WOW6432Node\Microsoft\Windows Kits\Installed Roots"
    )) {
        if (Test-Path $regPath) {
            $val = (Get-ItemProperty -Path $regPath -Name "KitsRoot10" -ErrorAction SilentlyContinue).KitsRoot10
            if ($val -and (Test-Path $val)) {
                $kitsRoot = $val.TrimEnd('\')
                break
            }
        }
    }
    if (-not $kitsRoot) {
        $fallbackKit = Join-Path ${env:ProgramFiles(x86)} "Windows Kits\10"
        if (Test-Path $fallbackKit) { $kitsRoot = $fallbackKit }
    }
    if (-not $kitsRoot) {
        $msg = "Windows 10/11 SDK not found"
        Write-Log $msg "ERROR"
        $issues.Add("$msg -> Install Windows 10/11 SDK via Visual Studio Installer.")
    } else {
        $sdkLibRoot = Join-Path $kitsRoot "Lib"
        if (Test-Path $sdkLibRoot) {
            $sdkDirs = @(Get-ChildItem -Path $sdkLibRoot -Directory | Sort-Object Name -Descending)
            foreach ($sd in $sdkDirs) {
                $hasKernel = Test-Path (Join-Path $sd.FullName "um\$Architecture\kernel32.lib")
                $hasOdbc   = Test-Path (Join-Path $sd.FullName "um\$Architecture\odbccp32.lib")
                $hasUcrt   = Test-Path (Join-Path $sd.FullName "ucrt\$Architecture\ucrt.lib")
                $hasInc    = Test-Path (Join-Path $kitsRoot "Include\$($sd.Name)\um\windows.h")
                if ($hasKernel -and $hasOdbc -and $hasUcrt -and $hasInc) {
                    $selectedSdkVersion = $sd.Name
                    break
                } else {
                    Write-Log "Skipping incomplete Windows SDK $($sd.Name) for $Architecture (kernel=$hasKernel, odbc=$hasOdbc, ucrt=$hasUcrt, inc=$hasInc)" "WARN"
                }
            }
        }
        if ($selectedSdkVersion) {
            Write-Log "Windows SDK: $selectedSdkVersion (KitsRoot10: $kitsRoot)" "OK"
        } else {
            $msg = "No complete Windows SDK ($Architecture desktop libraries + headers) found under $kitsRoot"
            Write-Log $msg "ERROR"
            $issues.Add("$msg -> Repair or install Windows 10/11 SDK (Desktop C++ x64 libs) in Visual Studio Installer.")
        }
    }

    # Ninja & dumpbin
    $ninjaExe = $null
    if ($selectedVs) {
        $vsNinja = Join-Path $selectedVs.installationPath "Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe"
        if (Test-Path $vsNinja) { $ninjaExe = $vsNinja }
    }
    if (-not $ninjaExe) {
        $ninjaCmd = Get-Command ninja -ErrorAction SilentlyContinue
        if ($ninjaCmd) { $ninjaExe = $ninjaCmd.Source }
    }
    if ($ninjaExe) {
        Write-Log "Ninja: $ninjaExe" "OK"
    } else {
        Write-Log "Ninja not found; will use Visual Studio MSBuild generator." "WARN"
    }

    $dumpbinExe = $null
    if ($selectedVs) {
        $dumpbinExe = Get-ChildItem -Path (Join-Path $selectedVs.installationPath "VC\Tools\MSVC") -Recurse -Filter "dumpbin.exe" -ErrorAction SilentlyContinue |
            Where-Object { $_.FullName -match '\\Hostx64\\x64\\dumpbin\.exe$' } |
            Select-Object -First 1 -ExpandProperty FullName
    }
    if ($dumpbinExe) {
        Write-Log "dumpbin.exe: $dumpbinExe" "OK"
    } else {
        Write-Log "dumpbin.exe not found; built-in PE import parser will be used." "WARN"
    }

    # WiX Toolset v5 & WixToolset.UI.wixext
    $wixExe = $null
    $wixCandidates = @(@(
        (Get-Command wix -ErrorAction SilentlyContinue | Select-Object -ExpandProperty Source -ErrorAction SilentlyContinue),
        (Join-Path $LocalWixDir "wix.exe"),
        (Join-Path $env:USERPROFILE ".dotnet\tools\wix.exe")
    ) | Where-Object { $_ -and (Test-Path $_) })

    $dotnetCmd = Get-Command dotnet -ErrorAction SilentlyContinue
    if ($wixCandidates.Count -gt 0) {
        $wixExe = $wixCandidates[0]
        $wixVer = (& $wixExe --version)
        Write-Log "WiX Toolset: $wixExe (version $wixVer)" "OK"
        $wixMajorMinor = ($wixVer -split '\+')[0]
        $extList = (& $wixExe extension list --global 2>&1) -join "`n"
        if ($extList -match "WixToolset\.UI\.wixext") {
            Write-Log "WiX extension WixToolset.UI.wixext is registered." "OK"
        } elseif ($AllowAutoInstallWix) {
            Write-Log "Adding WiX UI extension (WixToolset.UI.wixext/$wixMajorMinor)..."
            Invoke-LoggedCommand -FilePath $wixExe -Arguments @("extension", "add", "--global", "WixToolset.UI.wixext/$wixMajorMinor")
        } else {
            $msg = "WiX extension WixToolset.UI.wixext is not registered"
            Write-Log $msg "WARN"
            $warnings.Add("$msg -> Run: `"$wixExe`" extension add --global WixToolset.UI.wixext/$wixMajorMinor")
        }
    } elseif ($AllowAutoInstallWix -and $dotnetCmd) {
        Write-Log "WiX Toolset not found; installing WiX v5.0.2 locally via dotnet tool into $LocalWixDir..." "WARN"
        Invoke-LoggedCommand -FilePath $dotnetCmd.Source -Arguments @("tool", "install", "wix", "--version", "5.0.2", "--tool-path", $LocalWixDir)
        $wixExe = Join-Path $LocalWixDir "wix.exe"
        $wixVer = (& $wixExe --version)
        $wixMajorMinor = ($wixVer -split '\+')[0]
        $extList = (& $wixExe extension list --global 2>&1) -join "`n"
        if ($extList -notmatch "WixToolset\.UI\.wixext") {
            Invoke-LoggedCommand -FilePath $wixExe -Arguments @("extension", "add", "--global", "WixToolset.UI.wixext/$wixMajorMinor")
        }
        Write-Log "Installed WiX Toolset v$wixVer into $LocalWixDir" "OK"
    } elseif ($dotnetCmd) {
        $msg = "WiX Toolset v5 ('wix.exe') not currently installed locally (auto-installable via .NET SDK)"
        Write-Log $msg "WARN"
        $warnings.Add("$msg -> Run Option [1]/[4] or: dotnet tool install wix --version 5.0.2 --tool-path .tools\wix")
    } else {
        $msg = "WiX Toolset v5 ('wix.exe') not found and .NET SDK ('dotnet.exe') is unavailable"
        Write-Log $msg "ERROR"
        $issues.Add("$msg -> Install .NET 8 SDK (winget install Microsoft.DotNet.SDK.8) or WiX Toolset v5.")
    }

    # SignTool (optional)
    $signtoolExe = Get-Command signtool -ErrorAction SilentlyContinue | Select-Object -ExpandProperty Source -ErrorAction SilentlyContinue
    if (-not $signtoolExe -and $kitsRoot) {
        $sdkRoots = @((Join-Path $kitsRoot "bin"), "${env:ProgramFiles(x86)}\Windows Kits\10\bin") | Where-Object { $_ -and (Test-Path $_) } | Select-Object -Unique
        foreach ($root in $sdkRoots) {
            $foundSign = Get-ChildItem -Path $root -Recurse -Filter "signtool.exe" -ErrorAction SilentlyContinue |
                Where-Object { $_.FullName -match '\\x64\\signtool\.exe$' } |
                Sort-Object FullName -Descending |
                Select-Object -First 1 -ExpandProperty FullName
            if ($foundSign) {
                $signtoolExe = $foundSign
                break
            }
        }
    }
    if ($signtoolExe) {
        Write-Log "signtool.exe (optional signing): $signtoolExe" "OK"
    } else {
        Write-Log "signtool.exe not found (optional; only needed when signing with -Sign)." "WARN"
    }

    # Read-only check of multimedia runtime dependencies & repository assets
    if ($ReadOnlyReport) {
        Write-Log "Validating multimedia runtime dependencies & application resources" "STEP"
        $ffmpegBinDir = Join-Path $ThirdPartyDir "ffmpeg\bin"
        $requiredFfmpegDlls = @("avcodec-62.dll", "avformat-62.dll", "avutil-60.dll", "avfilter-11.dll", "swresample-6.dll", "swscale-9.dll")
        if ((Test-Path (Join-Path $ThirdPartyDir "ffmpeg\include\libavcodec\avcodec.h")) -and (Test-Path (Join-Path $ThirdPartyDir "ffmpeg\lib\avcodec.lib"))) {
            Write-Log "FFmpeg headers & import libraries present under thirdparty\ffmpeg" "OK"
        } else {
            $msg = "FFmpeg headers/libs not present under thirdparty\ffmpeg (CMake auto-downloads on build)"
            Write-Log $msg "WARN"
            $warnings.Add("$msg -> Run Option [1] or [4] with internet access to populate thirdparty\ffmpeg.")
        }
        $missingFfmpeg = @($requiredFfmpegDlls | Where-Object { -not (Test-Path (Join-Path $ffmpegBinDir $_)) })
        if ($missingFfmpeg.Count -eq 0) {
            Write-Log "All 6 required FFmpeg LGPL runtime DLLs present in thirdparty\ffmpeg\bin" "OK"
        } else {
            $msg = "Missing FFmpeg runtime DLL(s) in thirdparty\ffmpeg\bin: $($missingFfmpeg -join ', ')"
            Write-Log $msg "WARN"
            $warnings.Add("$msg -> Run Option [1] or [4] to restore FFmpeg binaries.")
        }

        foreach ($font in @("assets\fonts\NotoSans-Regular.ttf", "assets\fonts\NotoSans-Bold.ttf", "assets\fonts\OFL.txt", "assets\app_icon.bmp", "assets\app_icon.png")) {
            $fp = Join-Path $RepoRoot $font
            if (Test-Path $fp) {
                Write-Log "Application resource present: $font" "OK"
            } else {
                $msg = "Missing application resource: $font"
                Write-Log $msg "ERROR"
                $issues.Add("$msg -> Restore $font from repository.")
            }
        }
        foreach ($lic in @("LICENSE", "licenses\FFMPEG_CREDITS.txt", "licenses\LICENSE.lgpl-3", "licenses\LICENSE.sdl3", "licenses\LICENSE.imgui", "licenses\LICENSE.nfd")) {
            $lp = Join-Path $RepoRoot $lic
            if (Test-Path $lp) {
                Write-Log "License file present: $lic" "OK"
            } else {
                $msg = "Missing license file: $lic"
                Write-Log $msg "ERROR"
                $issues.Add("$msg -> Restore $lic from repository.")
            }
        }

        $builtExe = if (Test-Path (Join-Path $BuildDir "NaikAVPlayer.exe")) {
            Join-Path $BuildDir "NaikAVPlayer.exe"
        } elseif (Test-Path (Join-Path $BuildDir "Release\NaikAVPlayer.exe")) {
            Join-Path $BuildDir "Release\NaikAVPlayer.exe"
        } else {
            $null
        }
        if ($builtExe) {
            $builtDir = Split-Path $builtExe -Parent
            $sdlDll = Join-Path $builtDir "SDL3.dll"
            if (Test-Path $sdlDll) {
                Write-Log "Built Release binary & SDL3.dll present at $builtDir" "OK"
            } else {
                $msg = "NaikAVPlayer.exe exists in $builtDir but SDL3.dll is missing"
                Write-Log $msg "WARN"
                $warnings.Add("$msg -> Run Option [1] to rebuild and copy SDL3.dll.")
            }
        } else {
            Write-Log "No compiled Release NaikAVPlayer.exe in build-msi yet (will be built by Option [1] or [4])." "WARN"
        }
    }

    return [PSCustomObject]@{
        Issues             = $issues
        Warnings           = $warnings
        CmakeExe           = $cmakeExe
        SelectedVs         = $selectedVs
        CmakeGenerator     = $cmakeGenerator
        KitsRoot           = $kitsRoot
        SelectedSdkVersion = $selectedSdkVersion
        NinjaExe           = $ninjaExe
        DumpbinExe         = $dumpbinExe
        WixExe             = $wixExe
        SigntoolExe        = $signtoolExe
    }
}

try {
    # Map legacy -CleanOnly switch cleanly
    if ($CleanOnly) {
        Write-Log "Cleaning local build, staging, dependencies, and installer artifacts" "STEP"
        Clear-InstallerArtifacts -TargetDistDir $DistDir -IncludeLog $true
        Clear-BuildAndDependencies
        if (Test-Path $DistDir) {
            $remaining = @(Get-ChildItem -Path $DistDir -Force -ErrorAction SilentlyContinue)
            if ($remaining.Count -eq 0) { Remove-Item -Force $DistDir }
        }
        if (-not $CleanTools -and (Test-Path $ToolsRoot)) {
            # Clear-BuildAndDependencies already handles .tools; this branch preserves backward compatibility
        }
        Write-Log "Clean completed in $(Format-Duration $Stopwatch.Elapsed)." "OK"
        exit 0
    }

    if ($Action -eq "CleanInstaller") {
        Write-Log "Option 2: Clean Previously Generated Installers" "STEP"
        Clear-InstallerArtifacts -TargetDistDir $DistDir -IncludeLog $true
        Write-Log "Installer cleanup completed in $(Format-Duration $Stopwatch.Elapsed). Build artifacts and dependencies retained." "OK"
        exit 0
    }

    if ($Action -eq "CleanDependencies") {
        Write-Log "Option 3: Clean Build Artifacts and Dependencies" "STEP"
        Clear-BuildAndDependencies
        Write-Log "Build and dependency cleanup completed in $(Format-Duration $Stopwatch.Elapsed). Source code and project files preserved." "OK"
        exit 0
    }

    if ($Action -eq "Validate") {
        Write-Log "NaikAVPlayer Build & Packaging Environment Validation" "STEP"
        Write-Log "Repository Root : $RepoRoot"
        Write-Log "Target Arch     : $Architecture"
        Write-Log "Host OS         : $([System.Environment]::OSVersion.VersionString)"
        Write-Log "PowerShell      : $($PSVersionTable.PSVersion)"

        $envInfo = Inspect-BuildEnvironment -ReadOnlyReport

        Write-Log "Validation Summary" "STEP"
        if ($envInfo.Issues.Count -eq 0) {
            Write-Log "All mandatory build and packaging tools are available." "OK"
            if ($envInfo.Warnings.Count -gt 0) {
                Write-Log "$($envInfo.Warnings.Count) non-blocking warning(s) noted above." "WARN"
            }
            Write-Log "Validation completed in $(Format-Duration $Stopwatch.Elapsed)." "OK"
            exit 0
        } else {
            Write-Log "$($envInfo.Issues.Count) blocking issue(s) detected:" "ERROR"
            foreach ($iss in $envInfo.Issues) {
                Write-Log "  * $iss" "ERROR"
            }
            Write-Log "Validation failed in $(Format-Duration $Stopwatch.Elapsed)." "ERROR"
            exit 1
        }
    }

    # Actions: Build or Rebuild
    $isRebuild = ($Action -eq "Rebuild")
    if ($isRebuild) {
        $SkipClean = $false
        $SkipBuild = $false
        $CleanInstallerArtifacts = $true
    }

    New-Item -ItemType Directory -Force -Path $DistDir | Out-Null
    if (Test-Path $LogFile) { Remove-Item -Force $LogFile }
    $Script:EnableFileLogging = $true

    Write-Log "NaikAVPlayer Windows MSI Packaging Pipeline ($Action)" "STEP"
    Write-Log "Repository Root : $RepoRoot"
    Write-Log "Target Arch     : $Architecture"
    Write-Log "Output Dir      : $DistDir"
    Write-Log "Host OS         : $([System.Environment]::OSVersion.VersionString)"
    Write-Log "PowerShell      : $($PSVersionTable.PSVersion)"

    if ($isRebuild) {
        Write-Log "1. Cleaning all previous installers, build artifacts, and dependencies" "STEP"
        Clear-InstallerArtifacts -TargetDistDir $DistDir -IncludeLog $false
        Clear-BuildAndDependencies
    }

    # Validate environment & bootstrap WiX if missing (unless -Offline is set)
    Write-Log "Validating build environment and detecting dependencies" "STEP"
    $allowOnlineWix = -not $Offline.IsPresent
    $envInfo = Inspect-BuildEnvironment -AllowAutoInstallWix:$allowOnlineWix
    if ($envInfo.Issues.Count -gt 0) {
        throw ($envInfo.Issues -join "`n")
    }
    if ($Offline.IsPresent -and -not $envInfo.WixExe) {
        throw "Offline build requested (-Offline), but WiX Toolset v5 ('wix.exe') is not cached locally."
    }

    $cmakeExe           = $envInfo.CmakeExe
    $selectedVs         = $envInfo.SelectedVs
    $cmakeGenerator     = $envInfo.CmakeGenerator
    $selectedSdkVersion = $envInfo.SelectedSdkVersion
    $ninjaExe           = $envInfo.NinjaExe
    $dumpbinExe         = $envInfo.DumpbinExe
    $wixExe             = $envInfo.WixExe
    $signtoolExe        = $envInfo.SigntoolExe

    $shouldSign = $Sign.IsPresent -or (-not [string]::IsNullOrWhiteSpace($CertThumbprint)) -or (-not [string]::IsNullOrWhiteSpace($CertPfx))
    if ($shouldSign) {
        if (-not $signtoolExe) {
            throw "Code signing was requested, but signtool.exe was not found in PATH or Windows Kits."
        }
        if ([string]::IsNullOrWhiteSpace($CertThumbprint) -and [string]::IsNullOrWhiteSpace($CertPfx)) {
            throw "Code signing was requested, but neither -CertThumbprint nor -CertPfx was provided."
        }
    }

    # Import MSVC + validated Windows SDK environment via VsDevCmd.bat
    $vsDevCmd = Join-Path $selectedVs.installationPath "Common7\Tools\VsDevCmd.bat"
    if (Test-Path $vsDevCmd) {
        Write-Log "Importing MSVC environment via VsDevCmd.bat (-arch=$Architecture -winsdk=$selectedSdkVersion)..."
        $envDump = cmd /c "`"$vsDevCmd`" -arch=$Architecture -host_arch=x64 -winsdk=$selectedSdkVersion -no_logo >nul && set"
        if ($LASTEXITCODE -ne 0) {
            throw "VsDevCmd.bat failed with exit code $LASTEXITCODE"
        }
        foreach ($entry in $envDump) {
            $eqIdx = $entry.IndexOf('=')
            if ($eqIdx -gt 0) {
                $k = $entry.Substring(0, $eqIdx)
                $v = $entry.Substring($eqIdx + 1)
                [System.Environment]::SetEnvironmentVariable($k, $v, "Process")
            }
        }
    }

    # Clean previous build & staging (when not -SkipClean and not already cleaned by Rebuild)
    if (-not $isRebuild) {
        if (-not $SkipClean) {
            Write-Log "Cleaning previous build and staging artifacts" "STEP"
            if (-not $SkipBuild -and (Test-Path $BuildDir)) {
                Write-Log "Removing previous CMake build directory: $BuildDir"
                try {
                    Remove-Item -Recurse -Force $BuildDir -ErrorAction Stop
                } catch {
                    Write-Log "Could not fully remove $BuildDir ($($_.Exception.Message)); cleaning unlocked artifacts and reconfiguring with --fresh." "WARN"
                    foreach ($f in @("CMakeCache.txt", "NaikAVPlayer.exe", "NaikAVPlayer_tests.exe", "build.ninja")) {
                        $fp = Join-Path $BuildDir $f
                        if (Test-Path $fp) { Remove-Item -Force $fp -ErrorAction SilentlyContinue }
                    }
                }
            }
            if (Test-Path $StagingDir) {
                Write-Log "Removing previous staging directory: $StagingDir"
                Remove-Item -Recurse -Force $StagingDir
            }
            if ($CleanInstallerArtifacts) {
                Write-Log "Cleaning previous installer artifacts in: $DistDir"
                Clear-InstallerArtifacts -TargetDistDir $DistDir -IncludeLog $false
            }
        } else {
            Write-Log "Reusing existing build artifacts (-SkipClean); refreshing staging directory..." "STEP"
            if (Test-Path $StagingDir) {
                Remove-Item -Recurse -Force $StagingDir
            }
            if ($CleanInstallerArtifacts) {
                Clear-InstallerArtifacts -TargetDistDir $DistDir -IncludeLog $false
            }
        }
    }

    # Extract Version
    Write-Log "Extracting application version from centralized project configuration" "STEP"
    $cmakeListsPath = Join-Path $RepoRoot "CMakeLists.txt"
    $cmakeContent = Get-Content -Path $cmakeListsPath -Raw
    $rcPath = Join-Path $RepoRoot "src\app\resource.rc"
    $rcContent = if (Test-Path $rcPath) { Get-Content -Path $rcPath -Raw } else { "" }

    $extractedVersion = ""
    if ($cmakeContent -match 'project\s*\(\s*NaikAVPlayer\s+VERSION\s+(\d+\.\d+\.\d+(?:\.\d+)?)') {
        $extractedVersion = $Matches[1]
        Write-Log "Extracted version from CMakeLists.txt: $extractedVersion" "OK"
    } elseif ($rcContent -match 'PRODUCTVERSION\s+(\d+),(\d+),(\d+),(\d+)') {
        $extractedVersion = "$($Matches[1]).$($Matches[2]).$($Matches[3])"
        Write-Log "Extracted version from src/app/resource.rc: $extractedVersion" "OK"
    } else {
        throw "Could not extract application version from CMakeLists.txt or src/app/resource.rc."
    }

    $AppVersion = if (-not [string]::IsNullOrWhiteSpace($VersionOverride)) { $VersionOverride } else { $extractedVersion }
    if ($AppVersion -notmatch '^(\d+)\.(\d+)\.(\d+)$') {
        throw "Invalid MSI version format '$AppVersion'. Expected strict 3-part Major.Minor.Patch (e.g. 1.0.0) so Windows Installer Upgrade comparisons are unambiguous."
    }
    $vMaj = [int]$Matches[1]; $vMin = [int]$Matches[2]; $vPat = [int]$Matches[3]
    if ($vMaj -gt 255 -or $vMin -gt 255 -or $vPat -gt 65535) {
        throw "MSI version '$AppVersion' exceeds Windows Installer ProductVersion bounds (Major<=255, Minor<=255, Patch<=65535)."
    }
    Write-Log "Packaging Version: $AppVersion"

    # Compile Release Binary
    $isSingleConfig = [bool]$ninjaExe
    $releaseBinDir = if ($isSingleConfig) { $BuildDir } else { Join-Path $BuildDir "Release" }
    $exePath = Join-Path $releaseBinDir "NaikAVPlayer.exe"

    if (-not $SkipBuild) {
        Write-Log "Configuring and building NaikAVPlayer (Release / $Architecture)" "STEP"
        $needsFresh = ((Test-Path $BuildDir) -and (-not $SkipClean)) -or (-not (Test-Path (Join-Path $BuildDir "CMakeCache.txt")))
        $freshArg = if ($needsFresh -and (Test-Path $BuildDir)) { @("--fresh") } else { @() }
        $offlineArgs = @()
        if ($Offline.IsPresent) {
            foreach ($cachedDep in @("sdl3-src", "imgui-src", "nativefiledialog-extended-src")) {
                $depPath = Join-Path $BuildDir "_deps\$cachedDep"
                if (-not (Test-Path $depPath)) {
                    throw "Offline build requested (-Offline), but cached dependency is missing: $depPath"
                }
            }
            if (-not (Test-Path (Join-Path $ThirdPartyDir "ffmpeg\include\libavcodec\avcodec.h"))) {
                throw "Offline build requested (-Offline), but cached thirdparty\ffmpeg is missing."
            }
            $offlineArgs = @("-DFETCHCONTENT_FULLY_DISCONNECTED=ON")
            Write-Log "Offline build mode enabled (-DFETCHCONTENT_FULLY_DISCONNECTED=ON)." "OK"
        }

        if ($isSingleConfig) {
            Invoke-LoggedCommand -FilePath $cmakeExe -Arguments (@(
                "-S", $RepoRoot,
                "-B", $BuildDir
            ) + $freshArg + $offlineArgs + @(
                "-G", "Ninja",
                "-DCMAKE_MAKE_PROGRAM=$ninjaExe",
                "-DCMAKE_C_COMPILER=cl.exe",
                "-DCMAKE_CXX_COMPILER=cl.exe",
                "-DPLATFORM=WINDOWS",
                "-DCMAKE_BUILD_TYPE=Release",
                "-DTREAT_WARNINGS_AS_ERRORS=ON"
            )) -Description "Running CMake configure (Ninja + MSVC)..."
        } else {
            Invoke-LoggedCommand -FilePath $cmakeExe -Arguments (@(
                "-S", $RepoRoot,
                "-B", $BuildDir
            ) + $freshArg + $offlineArgs + @(
                "-G", $cmakeGenerator,
                "-A", $Architecture,
                "-DCMAKE_GENERATOR_INSTANCE=$($selectedVs.installationPath)",
                "-DCMAKE_SYSTEM_VERSION=$selectedSdkVersion",
                "-DPLATFORM=WINDOWS",
                "-DCMAKE_BUILD_TYPE=Release",
                "-DTREAT_WARNINGS_AS_ERRORS=ON"
            )) -Description "Running CMake configure ($cmakeGenerator)..."
        }

        $targets = @("NaikAVPlayer", "NaikMsiHelper")
        if ($RunTests) { $targets += "NaikAVPlayer_tests" }

        $buildArgs = @("--build", $BuildDir)
        if (-not $isSingleConfig) { $buildArgs += @("--config", "Release") }
        $buildArgs += @("--parallel", "--target") + $targets
        Invoke-LoggedCommand -FilePath $cmakeExe -Arguments $buildArgs -Description "Building Release binaries..."

        if ($RunTests) {
            $ctestExe = Join-Path (Split-Path $cmakeExe -Parent) "ctest.exe"
            $ctestArgs = @("--test-dir", $BuildDir, "--output-on-failure")
            if (-not $isSingleConfig) { $ctestArgs += @("-C", "Release") }
            Invoke-LoggedCommand -FilePath $ctestExe -Arguments $ctestArgs -Description "Running CTest unit test suite..."
        }
    } else {
        Write-Log "Skipping CMake build (-SkipBuild specified)" "STEP"
    }

    if (-not (Test-Path $exePath)) {
        throw "Expected Release executable not found at: $exePath"
    }
    Write-Log "Verified Release executable: $exePath ($((Get-Item $exePath).Length) bytes)" "OK"

    function Test-PeSecurityMitigations([string]$BinaryPath, [bool]$RequireCfg = $true) {
        $bytes = [System.IO.File]::ReadAllBytes($BinaryPath)
        $peOffset = [BitConverter]::ToInt32($bytes, 0x3C)
        $optHeaderStart = $peOffset + 24
        $dllChars = [BitConverter]::ToUInt16($bytes, $optHeaderStart + 70)
        $hasHighEntropy = ($dllChars -band 0x0020) -ne 0
        $hasDynamicBase = ($dllChars -band 0x0040) -ne 0
        $hasNxCompat    = ($dllChars -band 0x0100) -ne 0
        $hasGuardCf     = ($dllChars -band 0x4000) -ne 0
        if (-not ($hasHighEntropy -and $hasDynamicBase -and $hasNxCompat)) {
            throw "Binary $(Split-Path $BinaryPath -Leaf) failed PE ASLR/DEP security flags check (DllCharacteristics=0x$($dllChars.ToString('X4')))."
        }
        if ($RequireCfg -and -not $hasGuardCf) {
            throw "Binary $(Split-Path $BinaryPath -Leaf) missing Control Flow Guard (/GUARD:CF) flag (DllCharacteristics=0x$($dllChars.ToString('X4')))."
        }
        Write-Log ("PE mitigations verified for {0}: HighEntropyVA={1}, DynamicBase={2}, NX={3}, GuardCF={4}" -f (Split-Path $BinaryPath -Leaf), $hasHighEntropy, $hasDynamicBase, $hasNxCompat, $hasGuardCf) "OK"
    }
    Test-PeSecurityMitigations -BinaryPath $exePath -RequireCfg $true

    $msiHelperDll = Join-Path $releaseBinDir "NaikMsiHelper.dll"
    if (-not (Test-Path $msiHelperDll)) {
        throw "Expected MSI custom action helper DLL not found at: $msiHelperDll"
    }
    Test-PeSecurityMitigations -BinaryPath $msiHelperDll -RequireCfg $true

    # Resolve & Verify Runtime Dependencies
    Write-Log "Analyzing PE import graph and collecting runtime dependencies" "STEP"
    $systemDllPrefixes = @(
        "kernel32.dll", "user32.dll", "gdi32.dll", "advapi32.dll", "shell32.dll",
        "ole32.dll", "oleaut32.dll", "uuid.dll", "comdlg32.dll", "comctl32.dll",
        "shlwapi.dll", "winmm.dll", "imm32.dll", "version.dll", "setupapi.dll",
        "cfgmgr32.dll", "bcrypt.dll", "crypt32.dll", "ncrypt.dll", "secur32.dll",
        "ws2_32.dll", "iphlpapi.dll", "rpcrt4.dll", "ntdll.dll", "usp10.dll",
        "d2d1.dll", "dwrite.dll", "dxgi.dll", "d3d11.dll", "avrt.dll",
        "avicap32.dll", "dwmapi.dll", "uxtheme.dll", "powrprof.dll", "winspool.drv",
        "propsys.dll"
    )

    $visited = [System.Collections.Generic.HashSet[string]]::new([System.StringComparer]::OrdinalIgnoreCase)
    $queue = [System.Collections.Generic.Queue[string]]::new()
    $requiredLocalDlls = [System.Collections.Generic.List[string]]::new()
    $vcRedistNeeded = [System.Collections.Generic.List[string]]::new()

    $queue.Enqueue($exePath)
    $null = $visited.Add((Split-Path $exePath -Leaf))

    while ($queue.Count -gt 0) {
        $currentBin = $queue.Dequeue()
        $deps = Get-PeImports -BinaryPath $currentBin -DumpbinExe $dumpbinExe
        foreach ($dep in $deps) {
            $depLower = $dep.ToLowerInvariant()
            if ($visited.Contains($dep)) { continue }

            if ($depLower.StartsWith("api-ms-win-") -or $depLower.StartsWith("ext-ms-win-") -or ($systemDllPrefixes -contains $depLower)) {
                $null = $visited.Add($dep)
                continue
            }
            if ($depLower -match '^(vcruntime|msvcp|concrt).*\.dll$') {
                $vcRedistNeeded.Add($dep)
                $null = $visited.Add($dep)
                continue
            }

            $candidate = Join-Path $releaseBinDir $dep
            if (Test-Path $candidate) {
                $null = $visited.Add($dep)
                $requiredLocalDlls.Add($candidate)
                $queue.Enqueue($candidate)
            } else {
                Write-Log "Non-OS dependency '$dep' imported by $(Split-Path $currentBin -Leaf) not in Release bin dir; assuming Windows system DLL." "WARN"
                $null = $visited.Add($dep)
            }
        }
    }

    if ($vcRedistNeeded.Count -eq 0) {
        Write-Log "Verified static MSVC CRT (/MT): zero external VC++ Redistributable DLLs required." "OK"
    } else {
        Write-Log "Dynamic MSVC CRT dependencies detected ($($vcRedistNeeded -join ', ')); locating redistributable DLLs..." "WARN"
        $redistDirs = Get-ChildItem -Path (Join-Path $selectedVs.installationPath "VC\Redist\MSVC") -Recurse -Directory -ErrorAction SilentlyContinue |
            Where-Object { $_.FullName -match "\\$Architecture\\Microsoft\.VC\d+\.CRT$" }
        foreach ($vcDll in $vcRedistNeeded) {
            $foundVc = $null
            foreach ($rd in $redistDirs) {
                $testPath = Join-Path $rd.FullName $vcDll
                if (Test-Path $testPath) { $foundVc = $testPath; break }
            }
            if (-not $foundVc) {
                throw "Required VC++ Redistributable DLL '$vcDll' was not found in Visual Studio Redist folder."
            }
            $requiredLocalDlls.Add($foundVc)
        }
    }

    Write-Log "Resolved $($requiredLocalDlls.Count) required runtime DLL(s):" "OK"
    foreach ($dll in ($requiredLocalDlls | Sort-Object)) {
        $dllLeaf = Split-Path $dll -Leaf
        Write-Log "  + $dllLeaf ($((Get-Item $dll).Length) bytes)"
        $requireCfg = ($dllLeaf -ieq "SDL3.dll")
        Test-PeSecurityMitigations -BinaryPath $dll -RequireCfg $requireCfg
    }

    # Prepare Staging Directory
    Write-Log "Preparing installer staging directory: $StagingDir" "STEP"
    New-Item -ItemType Directory -Force -Path $StagingDir | Out-Null
    New-Item -ItemType Directory -Force -Path (Join-Path $StagingDir "assets\fonts") | Out-Null
    New-Item -ItemType Directory -Force -Path (Join-Path $StagingDir "licenses") | Out-Null

    Copy-Item -Path $exePath -Destination (Join-Path $StagingDir "NaikAVPlayer.exe") -Force
    foreach ($dll in $requiredLocalDlls) {
        Copy-Item -Path $dll -Destination (Join-Path $StagingDir (Split-Path $dll -Leaf)) -Force
    }

    Set-Content -Path (Join-Path $StagingDir "installed.flag") -Value "Installed via NaikAVPlayer Windows Installer. User settings, playlists, and screenshots are stored in %APPDATA%\NaikAVPlayer." -Encoding ASCII

    foreach ($doc in @("README.md", "help.md", "LICENSE")) {
        $srcDoc = Join-Path $RepoRoot $doc
        if (-not (Test-Path $srcDoc)) { throw "Required documentation/license file missing: $srcDoc" }
        Copy-Item -Path $srcDoc -Destination (Join-Path $StagingDir $doc) -Force
    }

    Copy-Item -Path (Join-Path $RepoRoot "assets\app_icon.bmp") -Destination (Join-Path $StagingDir "assets\app_icon.bmp") -Force
    Copy-Item -Path (Join-Path $RepoRoot "assets\app_icon.png") -Destination (Join-Path $StagingDir "assets\app_icon.png") -Force
    Copy-Item -Path $AppIconPath -Destination (Join-Path $StagingDir "assets\app_icon.ico") -Force
    Copy-Item -Path (Join-Path $RepoRoot "assets\fonts\*") -Destination (Join-Path $StagingDir "assets\fonts") -Force

    Copy-Item -Path (Join-Path $RepoRoot "licenses\*") -Destination (Join-Path $StagingDir "licenses") -Force
    $ffmpegLic = Join-Path $RepoRoot "thirdparty\ffmpeg\LICENSE.txt"
    if (Test-Path $ffmpegLic) {
        Copy-Item -Path $ffmpegLic -Destination (Join-Path $StagingDir "licenses\FFMPEG_LICENSE.txt") -Force
    }

    if ($shouldSign) {
        foreach ($binToSign in @((Join-Path $StagingDir "NaikAVPlayer.exe"), $msiHelperDll)) {
            Write-Log "Signing $(Split-Path $binToSign -Leaf)..."
            $signArgs = @("sign", "/fd", "SHA256")
            if ($CertThumbprint) { $signArgs += @("/sha1", $CertThumbprint) }
            elseif ($CertPfx) {
                $signArgs += @("/f", $CertPfx)
                if ($CertPassword) { $signArgs += @("/p", $CertPassword) }
            }
            if ($TimestampUrl) { $signArgs += @("/tr", $TimestampUrl, "/td", "SHA256") }
            $signArgs += $binToSign
            Invoke-LoggedCommand -FilePath $signtoolExe -Arguments $signArgs
        }
    }

    $stagedFiles = @(Get-ChildItem -Path $StagingDir -Recurse -File)
    $stagedSizeMB = [Math]::Round((($stagedFiles | Measure-Object -Property Length -Sum).Sum / 1MB), 2)
    Write-Log "Staging complete: $($stagedFiles.Count) files ($stagedSizeMB MB uncompressed)" "OK"

    # Build MSI Installer
    Write-Log "Building MSI installer via WiX Toolset" "STEP"
    $msiName = "NaikAVPlayer_${AppVersion}_${Architecture}.msi"
    $msiPath = Join-Path $DistDir $msiName
    $wixPdbPath = Join-Path $BuildDir "NaikAVPlayer_${AppVersion}_${Architecture}.wixpdb"
    $wixTmpDir  = Join-Path $BuildDir "wix-tmp"
    if (Test-Path $wixTmpDir) { Remove-Item -Recurse -Force $wixTmpDir }
    New-Item -ItemType Directory -Force -Path $wixTmpDir | Out-Null
    if (Test-Path $msiPath) { Remove-Item -Force $msiPath }

    Invoke-LoggedCommand -FilePath $wixExe -Arguments @(
        "build", $WixSource, $WixCustomUi,
        "-arch", $Architecture,
        "-ext", "WixToolset.UI.wixext",
        "-sw1101",
        "-intermediatefolder", $wixTmpDir,
        "-d", "Version=$AppVersion",
        "-d", "StagingDir=$StagingDir",
        "-d", "AssetsDir=$WixAssetsDir",
        "-d", "AppIconPath=$AppIconPath",
        "-d", "MsiHelperDll=$msiHelperDll",
        "-pdb", $wixPdbPath,
        "-o", $msiPath
    ) -Description "Compiling and linking MSI package ($msiName)..."

    if (-not (Test-Path $msiPath)) {
        throw "MSI generation failed: expected output not found at $msiPath"
    }

    if ($shouldSign) {
        Write-Log "Signing MSI package ($msiName)..."
        $signArgs = @("sign", "/fd", "SHA256", "/d", "NaikAVPlayer Installer", "/du", "https://github.com/sanjeev-naik/NaikAVPlayer")
        if ($CertThumbprint) { $signArgs += @("/sha1", $CertThumbprint) }
        elseif ($CertPfx) {
            $signArgs += @("/f", $CertPfx)
            if ($CertPassword) { $signArgs += @("/p", $CertPassword) }
        }
        if ($TimestampUrl) { $signArgs += @("/tr", $TimestampUrl, "/td", "SHA256") }
        $signArgs += $msiPath
        Invoke-LoggedCommand -FilePath $signtoolExe -Arguments $signArgs
    }

    # Validate MSI & Checksum
    Write-Log "Validating MSI database and generating checksums" "STEP"
    Invoke-LoggedCommand -FilePath $wixExe -Arguments @(
        "msi", "validate", $msiPath,
        "-intermediateFolder", $wixTmpDir,
        "-pdb", $wixPdbPath
    ) -Description "Running WiX ICE validation on $msiName..."
    if (Test-Path $wixTmpDir) { Remove-Item -Recurse -Force $wixTmpDir }

    $installerCom = New-Object -ComObject WindowsInstaller.Installer
    $msiDb = $installerCom.GetType().InvokeMember("OpenDatabase", "InvokeMethod", $null, $installerCom, ([object[]]@([string]$msiPath, [int]0)))

    function Get-MsiPropertyValue([string]$PropName) {
        $sql = 'SELECT `Value` FROM `Property` WHERE `Property` = ''' + $PropName + ''''
        $view = $msiDb.GetType().InvokeMember("OpenView", "InvokeMethod", $null, $msiDb, ([object[]]@([string]$sql)))
        $view.GetType().InvokeMember("Execute", "InvokeMethod", $null, $view, @()) | Out-Null
        $rec = $view.GetType().InvokeMember("Fetch", "InvokeMethod", $null, $view, @())
        $val = if ($rec) { $rec.GetType().InvokeMember("StringData", "GetProperty", $null, $rec, ([object[]]@([int]1))) } else { "" }
        $view.GetType().InvokeMember("Close", "InvokeMethod", $null, $view, @()) | Out-Null
        return $val
    }

    $msiProductName    = Get-MsiPropertyValue "ProductName"
    $msiProductVersion = Get-MsiPropertyValue "ProductVersion"
    $msiProductCode    = Get-MsiPropertyValue "ProductCode"
    $msiUpgradeCode    = Get-MsiPropertyValue "UpgradeCode"
    $msiManufacturer   = Get-MsiPropertyValue "Manufacturer"
    $summaryInfo       = $msiDb.GetType().InvokeMember("SummaryInformation", "GetProperty", $null, $msiDb, @())
    $msiPackageCode    = $summaryInfo.GetType().InvokeMember("Property", "GetProperty", $null, $summaryInfo, ([object[]]@([int]9)))

    $fileSql = 'SELECT `FileName` FROM `File`'
    $fileView = $msiDb.GetType().InvokeMember("OpenView", "InvokeMethod", $null, $msiDb, ([object[]]@([string]$fileSql)))
    $fileView.GetType().InvokeMember("Execute", "InvokeMethod", $null, $fileView, @()) | Out-Null
    $msiFiles = [System.Collections.Generic.List[string]]::new()
    while ($true) {
        $fRec = $fileView.GetType().InvokeMember("Fetch", "InvokeMethod", $null, $fileView, @())
        if (-not $fRec) { break }
        $rawName = $fRec.GetType().InvokeMember("StringData", "GetProperty", $null, $fRec, ([object[]]@([int]1)))
        $longName = if ($rawName -match '\|(.+)$') { $Matches[1] } else { $rawName }
        $msiFiles.Add($longName)
    }
    $fileView.GetType().InvokeMember("Close", "InvokeMethod", $null, $fileView, @()) | Out-Null

    $caSql = 'SELECT `Action` FROM `CustomAction`'
    $caView = $msiDb.GetType().InvokeMember("OpenView", "InvokeMethod", $null, $msiDb, ([object[]]@([string]$caSql)))
    $caView.GetType().InvokeMember("Execute", "InvokeMethod", $null, $caView, @()) | Out-Null
    $customActions = [System.Collections.Generic.List[string]]::new()
    while ($true) {
        $caRec = $caView.GetType().InvokeMember("Fetch", "InvokeMethod", $null, $caView, @())
        if (-not $caRec) { break }
        $customActions.Add($caRec.GetType().InvokeMember("StringData", "GetProperty", $null, $caRec, ([object[]]@([int]1))))
    }
    $caView.GetType().InvokeMember("Close", "InvokeMethod", $null, $caView, @()) | Out-Null
    $allowedCa = @(
        "WixUIPrintEula_X64",
        "DetectExistingInstallations",
        "CleanupLegacyInconsistentInstalls",
        "UninstallExistingInstallations",
        "PreventDowngrading",
        "SetARPINSTALLLOCATION",
        "SetINSTALLFOLDER"
    )
    $unexpectedCa = @($customActions | Where-Object { $allowedCa -notcontains $_ })
    if ($unexpectedCa.Count -gt 0) {
        throw "MSI CustomAction table contains unexpected entries: $($unexpectedCa -join ', ')"
    }

    [System.Runtime.InteropServices.Marshal]::ReleaseComObject($summaryInfo) | Out-Null
    [System.Runtime.InteropServices.Marshal]::ReleaseComObject($msiDb) | Out-Null
    [System.Runtime.InteropServices.Marshal]::ReleaseComObject($installerCom) | Out-Null

    $forbidden = $msiFiles | Where-Object { $_ -match '(\.pdb|\.lib|\.exp|\.ilk|ffmpeg\.exe|ffplay\.exe|ffprobe\.exe|avdevice-62\.dll|NaikMsiHelper|hd_test_video|test_audio|screenshot)' }
    if ($forbidden) {
        throw "MSI File table contains prohibited development or test artifacts: $($forbidden -join ', ')"
    }

    Write-Log "MSI Metadata Verification:" "OK"
    Write-Log "  ProductName    : $msiProductName"
    Write-Log "  ProductVersion : $msiProductVersion"
    Write-Log "  ProductCode    : $msiProductCode"
    Write-Log "  PackageCode    : $msiPackageCode"
    Write-Log "  UpgradeCode    : $msiUpgradeCode"
    Write-Log "  Manufacturer   : $msiManufacturer"
    Write-Log "  Packaged Files : $($msiFiles.Count)"

    $msiInfo = Get-Item $msiPath
    $msiSizeMB = [Math]::Round(($msiInfo.Length / 1MB), 2)
    $sha256 = (Get-FileHash -Path $msiPath -Algorithm SHA256).Hash.ToLowerInvariant()
    $shaFile = "$msiPath.sha256"
    Set-Content -Path $shaFile -Value "$sha256  $msiName" -Encoding ASCII

    Write-Log "Packaging Summary" "STEP"
    Write-Log "Version         : $AppVersion" "OK"
    Write-Log "Architecture    : $Architecture" "OK"
    Write-Log "Installer Size  : $msiSizeMB MB ($($msiInfo.Length) bytes)" "OK"
    Write-Log "Output Location : $msiPath" "OK"
    Write-Log "SHA-256 File    : $shaFile"
    Write-Log "SHA-256 Digest  : $sha256"
    Write-Log "Build Log       : $LogFile"
    Write-Log "Completed in $(Format-Duration $Stopwatch.Elapsed)." "OK"
}
catch {
    Write-Log "PACKAGING FAILED: $($_.Exception.Message)" "ERROR"
    if ($_.ScriptStackTrace -and $Script:EnableFileLogging -and (Test-Path (Split-Path $LogFile -Parent))) {
        Add-Content -Path $LogFile -Value $_.ScriptStackTrace -Encoding UTF8
    }
    Write-Log "Elapsed before failure: $(Format-Duration $Stopwatch.Elapsed)" "ERROR"
    exit 1
}
