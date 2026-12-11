<#
.SYNOPSIS
    Builds Argon Browser into dist\Argon.

.DESCRIPTION
    Downloads the latest official Firefox (verifying Mozilla's code signature) and
    uBlock Origin from addons.mozilla.org, then layers Argon on top: engine and
    privacy settings, enterprise policies, the Argon interface and start page,
    the Argon icon, and Argon.exe, a launcher with its own portable profile.

    Re-run it any time to update. Your profile in dist\Argon\data is kept.

.PARAMETER Refresh
    Download Firefox and uBlock Origin again even if a copy is cached in .cache.

.PARAMETER Shortcut
    Also add Argon to the Start menu.
#>
[CmdletBinding()]
param(
    [switch]$Refresh,
    [switch]$Shortcut
)

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'

$Root  = $PSScriptRoot
$Src   = Join-Path $Root 'src'
$Cache = Join-Path $Root '.cache'
$Dist  = Join-Path $Root 'dist\Argon'
$Core  = Join-Path $Dist 'core'

function Write-Step([string]$Message) { Write-Host "==> $Message" -ForegroundColor Magenta }

function Get-Download([string]$Url, [string]$Destination) {
    if ((Test-Path $Destination) -and -not $Refresh) {
        Write-Host "    using cached $(Split-Path -Leaf $Destination)"
        return
    }
    $part = "$Destination.part"
    & curl.exe --fail --location --silent --show-error --retry 3 --output $part $Url
    if ($LASTEXITCODE -ne 0) {
        Remove-Item -Force -ErrorAction SilentlyContinue $part
        throw "Download failed: $Url"
    }
    Move-Item -Force $part $Destination
}

# Argon must not be running from the folder we are about to replace.
$running = Get-Process -Name firefox -ErrorAction SilentlyContinue |
    Where-Object { $_.Path -and $_.Path.StartsWith($Core, [StringComparison]::OrdinalIgnoreCase) }
if ($running) { throw 'Argon is running. Close it, then run build.ps1 again.' }

# The launcher is C++: find the MSVC toolchain before downloading anything.
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
$vsPath = if (Test-Path $vswhere) {
    & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
}
$VcVars = if ($vsPath) { Join-Path $vsPath 'VC\Auxiliary\Build\vcvarsall.bat' }
if (-not $VcVars -or -not (Test-Path $VcVars)) {
    throw 'MSVC was not found. Install Visual Studio 2022 Build Tools with the "Desktop development with C++" workload.'
}
$VcArch = if ($env:PROCESSOR_ARCHITECTURE -eq 'ARM64') { 'arm64' } else { 'x64' }

New-Item -ItemType Directory -Force $Cache, $Dist | Out-Null

# -- 1. Firefox ----------------------------------------------------------------
$arch = if ($env:PROCESSOR_ARCHITECTURE -eq 'ARM64') { 'win64-aarch64' } else { 'win64' }
$setup = Join-Path $Cache "firefox-setup-$arch.exe"
Write-Step "Downloading Firefox ($arch) from download.mozilla.org"
Get-Download "https://download.mozilla.org/?product=firefox-latest-ssl&os=$arch&lang=en-US" $setup

$sig = Get-AuthenticodeSignature $setup
if ($sig.Status -ne 'Valid' -or $sig.SignerCertificate.Subject -notmatch 'O=Mozilla Corporation') {
    Remove-Item -Force $setup
    throw "The Firefox installer is not validly signed by Mozilla ($($sig.Status)). It was deleted; run build.ps1 again."
}
Write-Host "    signature valid: $($sig.SignerCertificate.Subject.Split(',')[0])"

# -- 2. uBlock Origin ----------------------------------------------------------
$xpi = Join-Path $Cache 'ublock-origin.xpi'
Write-Step 'Downloading uBlock Origin from addons.mozilla.org'
Get-Download 'https://addons.mozilla.org/firefox/downloads/latest/ublock-origin/latest.xpi' $xpi

Add-Type -AssemblyName System.IO.Compression.FileSystem
$zip = [System.IO.Compression.ZipFile]::OpenRead($xpi)
try {
    $manifestEntry = $zip.GetEntry('manifest.json')
    $signed = $zip.Entries | Where-Object { $_.FullName -like 'META-INF/*' }
    if (-not $manifestEntry -or -not $signed) { throw 'not a signed add-on' }
    $reader = New-Object System.IO.StreamReader($manifestEntry.Open())
    $manifest = $reader.ReadToEnd() | ConvertFrom-Json
    $reader.Dispose()
    $geckoId = $manifest.browser_specific_settings.gecko.id
    if (-not $geckoId) { $geckoId = $manifest.applications.gecko.id }
    if ($geckoId -ne 'uBlock0@raymondhill.net') { throw "unexpected add-on id '$geckoId'" }
    $uboVersion = $manifest.version
} catch {
    $zip.Dispose(); $zip = $null
    Remove-Item -Force $xpi
    throw "The uBlock Origin download is not valid ($($_.Exception.Message)). It was deleted; run build.ps1 again."
} finally {
    if ($zip) { $zip.Dispose() }
}
Write-Host "    uBlock Origin $uboVersion"

# -- 3. Unpack the engine ------------------------------------------------------
Write-Step 'Unpacking the engine'
$stage = Join-Path ([System.IO.Path]::GetTempPath()) ('argon-build-' + [guid]::NewGuid().ToString('N'))
try {
    $proc = Start-Process -FilePath $setup -ArgumentList "/ExtractDir=$stage" -Wait -PassThru
    if ($proc.ExitCode -ne 0) { throw "The Firefox installer exited with code $($proc.ExitCode)." }
    $extracted = @("$stage\core", $stage) | Where-Object { Test-Path (Join-Path $_ 'firefox.exe') } | Select-Object -First 1
    if (-not $extracted) { throw 'firefox.exe was not found in the unpacked installer.' }

    if (Test-Path $Core) { Remove-Item -Recurse -Force $Core }
    Copy-Item -Recurse $extracted $Core
} finally {
    Remove-Item -Recurse -Force -ErrorAction SilentlyContinue $stage
}
$ffVersion = (Select-String -Path (Join-Path $Core 'application.ini') -Pattern '^Version=(.+)$').Matches[0].Groups[1].Value
Write-Host "    engine: Firefox $ffVersion"

# -- 4. Layer Argon on top -----------------------------------------------------
Write-Step 'Applying Argon'
$overlay = Join-Path $Src 'core'
Get-ChildItem -Recurse -File $overlay | ForEach-Object {
    $target = Join-Path $Core $_.FullName.Substring($overlay.Length + 1)
    New-Item -ItemType Directory -Force (Split-Path $target) | Out-Null
    Copy-Item -Force $_.FullName $target
}
$extDir = Join-Path $Core 'distribution\extensions'
New-Item -ItemType Directory -Force $extDir | Out-Null
Copy-Item -Force $xpi (Join-Path $extDir 'uBlock0@raymondhill.net.xpi')

# -- 5. Logo -------------------------------------------------------------------
Write-Step 'Drawing the Argon logo'
$art = Join-Path $Cache 'art'
if (Test-Path $art) { Remove-Item -Recurse -Force $art }
& (Join-Path $Src 'branding\make-icon.ps1') -OutDir $art
$ico = Join-Path $art 'argon.ico'
$icoPrivate = Join-Path $art 'argon-private.ico'
# The PNGs replace Firefox's logo inside the browser (argon.cfg maps them).
Copy-Item -Force (Join-Path $art '*.png') (Join-Path $Core 'argon\branding')
# Window icons: the main window, and every other window (Library, dialogs).
$iconDir = Join-Path $Core 'browser\chrome\icons\default'
New-Item -ItemType Directory -Force $iconDir | Out-Null
Copy-Item -Force $ico (Join-Path $iconDir 'main-window.ico')
Copy-Item -Force $ico (Join-Path $iconDir 'default.ico')

# -- 6. Launcher (C++) ---------------------------------------------------------
Write-Step 'Compiling Argon.exe (C++, MSVC)'
$exe = Join-Path $Dist 'Argon.exe'
$work = Join-Path $Cache 'launcher-build'
if (Test-Path $work) { Remove-Item -Recurse -Force $work }
New-Item -ItemType Directory -Force $work | Out-Null
Copy-Item (Join-Path $Src 'launcher\argon.cpp'), (Join-Path $Src 'launcher\argon.rc') $work
Copy-Item $ico (Join-Path $work 'argon.ico')
Copy-Item $icoPrivate (Join-Path $work 'argon-private.ico')
$compile = Join-Path $work 'compile.cmd'
@"
@echo off
call "$VcVars" $VcArch >nul 2>&1 || exit /b 1
cd /d "$work" || exit /b 1
rc /nologo /fo argon.res argon.rc || exit /b 1
cl /nologo /O2 /MT /W4 /EHsc /std:c++17 /DUNICODE /D_UNICODE argon.cpp argon.res /Fe:"$exe" /link /SUBSYSTEM:WINDOWS /MANIFEST:EMBED /MANIFESTUAC:"level='asInvoker' uiAccess='false'" user32.lib shell32.lib || exit /b 1
"@ | Set-Content -Encoding ascii $compile
# Merge stderr inside cmd: Windows PowerShell treats native stderr as a terminating error.
$clOutput = & cmd.exe /d /c "`"$compile`" 2>&1"
if ($LASTEXITCODE -ne 0 -or -not (Test-Path $exe)) { $clOutput | Write-Host; throw 'Compiling the launcher failed.' }
Remove-Item -Recurse -Force $work

# The engine's programs get Argon's icon and name (Task Manager, taskbar).
# Argon.exe does the same at every start, so Firefox's own updates are covered.
Write-Step 'Branding the engine'
$brand = Start-Process -FilePath $exe -ArgumentList '--brand-only' -Wait -PassThru
if ($brand.ExitCode -ne 0) {
    Write-Warning "Argon.exe could not brand the engine (exit code $($brand.ExitCode)); it keeps Mozilla's icon in Task Manager."
}

# -- 7. Start menu (optional) --------------------------------------------------
if ($Shortcut) {
    Write-Step 'Adding Argon to the Start menu'
    $lnk = Join-Path ([Environment]::GetFolderPath('Programs')) 'Argon.lnk'
    $shell = New-Object -ComObject WScript.Shell
    $link = $shell.CreateShortcut($lnk)
    $link.TargetPath = $exe
    $link.WorkingDirectory = $Dist
    $link.IconLocation = "$exe,0"
    $link.Description = 'Argon Browser'
    $link.Save()
}

Write-Host ''
Write-Host "Argon is ready: $exe" -ForegroundColor Green
Write-Host "  engine Firefox $ffVersion, uBlock Origin $uboVersion"
