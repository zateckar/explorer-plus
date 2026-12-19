<#
.SYNOPSIS
    Release build + zip of Explorer Plus (used by the GitHub workflow; runs the same locally).

.EXAMPLE
    pwsh tools/package.ps1 -Version 1.2.0
    # -> dist/explorer-plus-1.2.0-win-x64.zip and dist/SHA256SUMS.txt

.NOTES
    Needs MinGW-w64 g++ (with windres) and CMake on PATH, plus Ninja, GNU Make (make) or
    MinGW's mingw32-make.
    Set SIGN_PFX / SIGN_PFX_PASSWORD to sign the exe and to ship the passkey provider's
    package beside it, signed (explorer-plus-passkeys.msix: Windows SDK signtool and
    makeappx). The package's publisher is the certificate's subject, built into the exe too.
    For the package to install on users' PCs without Developer Mode, the certificate must
    chain to a root Windows trusts (a public code-signing certificate); with a self-signed
    one, each PC needs it in Local Machine > Trusted People first.
#>
param(
    [string]$Version = "",          # major.minor.patch; empty: the CMakeLists default
    [string]$Label = "",            # text in the file properties and the zip name (default: the version)
    [int]$Build = 0,                # fourth version number (CI run number)
    [string]$BuildDir = "build-release",
    [string]$OutDir = "dist",
    [string]$Generator = ""         # default: Ninja, else Unix Makefiles (make), else MinGW Makefiles
)
$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
Push-Location $root
try {
    if (-not $Generator) {
        $Generator = if (Get-Command ninja -ErrorAction SilentlyContinue) { "Ninja" }
                     elseif (Get-Command make -ErrorAction SilentlyContinue) { "Unix Makefiles" }
                     elseif (Get-Command mingw32-make -ErrorAction SilentlyContinue) { "MinGW Makefiles" }
                     else { throw "no build tool: install Ninja or a make" }
    }
    # the Windows SDK tool `name`: the newest SDK by version (as text, 10.0.9xxx would sort after 10.0.22621)
    function Find-SdkTool([string]$name) {
        $t = Get-ChildItem "${env:ProgramFiles(x86)}\Windows Kits\10\bin\*\x64\$name" -ErrorAction SilentlyContinue |
            Sort-Object { $v = $null; if ([version]::TryParse($_.Directory.Parent.Name, [ref]$v)) { $v } else { [version]"0.0" } } -Descending |
            Select-Object -First 1
        if (-not $t) { throw "$name not found (Windows SDK)" }
        $t.FullName
    }
    function Invoke-Sign([string]$file) {
        # (the timestamp server fails a request now and then: three tries)
        for ($try = 1; $try -le 3; $try++) {
            & (Find-SdkTool signtool.exe) sign /fd SHA256 /f $env:SIGN_PFX /p $env:SIGN_PFX_PASSWORD `
                /tr http://timestamp.digicert.com /td SHA256 /d "Explorer Plus" $file
            if (-not $LASTEXITCODE) { break }
            if ($try -eq 3) { throw "signing $file failed" }
            Start-Sleep -Seconds (10 * $try)
        }
        & (Find-SdkTool signtool.exe) verify /pa /q $file        # (a signature that doesn't validate fails here)
        if ($LASTEXITCODE) { throw "the signature of $file does not verify" }
    }

    # the passkey package's publisher: exactly the signing certificate's subject (signtool
    # refuses a package whose publisher differs); unsigned builds keep CMake's default
    $publisher = "CN=Explorer Plus"
    if ($env:SIGN_PFX) {
        $cert = [Security.Cryptography.X509Certificates.X509Certificate2]::new($env:SIGN_PFX, $env:SIGN_PFX_PASSWORD, "EphemeralKeySet")
        $publisher = $cert.Subject
        $cert.Dispose()
        Write-Host "package publisher: $publisher"
    }

    # every version setting is passed each time: CMake caches them across runs
    $cfg = @("-S", ".", "-B", $BuildDir, "-G", $Generator, "-DCMAKE_BUILD_TYPE=Release",
             "-DEXPLORERPLUS_BUILD=$Build", "-DEXPLORERPLUS_VERSION_LABEL=$Label",
             "-DEXPLORERPLUS_PACKAGE_PUBLISHER=$publisher")
    $cfg += if ($Version) { "-DEXPLORERPLUS_VERSION=$Version" } else { "-UEXPLORERPLUS_VERSION" }
    & cmake @cfg
    if ($LASTEXITCODE) { throw "cmake configure failed" }
    & cmake --build $BuildDir --config Release -j 4
    if ($LASTEXITCODE) { throw "build failed" }

    $exe = Join-Path $BuildDir "explorer-plus.exe"
    if (-not (Test-Path $exe)) { throw "$exe was not produced" }

    # optional Authenticode signing: SIGN_PFX (path to a .pfx) + SIGN_PFX_PASSWORD
    $msix = $null
    if ($env:SIGN_PFX) {
        Invoke-Sign $exe

        # the passkey provider's package (src/pw_passkey.h): the exe writes its files (the
        # same ones it registers unsigned under Developer Mode), makeappx packs them
        $pkgDir = Join-Path (Resolve-Path $BuildDir) "passkey-package"
        if (Test-Path $pkgDir) { Remove-Item -Recurse -Force $pkgDir }
        $p = Start-Process -FilePath $exe -ArgumentList "--passkey-package", "`"$pkgDir`"" -Wait -PassThru
        if ($p.ExitCode -or -not (Test-Path (Join-Path $pkgDir "AppxManifest.xml"))) { throw "the passkey package's files were not written ($($p.ExitCode))" }
        $msix = Join-Path $BuildDir "explorer-plus-passkeys.msix"
        # /nv: a package with external content (the exe beside it) fails makeappx's checks for full packages
        & (Find-SdkTool makeappx.exe) pack /d $pkgDir /p $msix /nv /o
        if ($LASTEXITCODE) { throw "makeappx failed" }
        Invoke-Sign $msix
    }
    $ver = (Get-Item $exe).VersionInfo.ProductVersion
    $name = "explorer-plus-$ver-win-x64"

    New-Item -ItemType Directory -Force $OutDir | Out-Null
    $stage = Join-Path $OutDir $name
    if (Test-Path $stage) { Remove-Item -Recurse -Force $stage }
    New-Item -ItemType Directory $stage | Out-Null
    Copy-Item $exe $stage
    if ($msix) { Copy-Item $msix $stage }
    foreach ($f in "README.md", "LICENSE") { if (Test-Path $f) { Copy-Item $f $stage } }

    $zip = Join-Path $OutDir "$name.zip"
    if (Test-Path $zip) { Remove-Item -Force $zip }
    Compress-Archive -Path (Join-Path $stage "*") -DestinationPath $zip
    Remove-Item -Recurse -Force $stage
    $zips = @($zip)

    # the split-off debug info: crash dumps from this build are resolved against it
    $dbg = Join-Path $BuildDir "explorer-plus.debug"
    if (Test-Path $dbg) {
        $symZip = Join-Path $OutDir "$name-symbols.zip"
        if (Test-Path $symZip) { Remove-Item -Force $symZip }
        Compress-Archive -Path $dbg -DestinationPath $symZip
        $zips += $symZip
    }

    $sums = foreach ($z in $zips) {
        "{0}  {1}" -f (Get-FileHash $z -Algorithm SHA256).Hash.ToLower(), (Split-Path -Leaf $z)
    }
    # LF line ends: `sha256sum -c` reads the file name with a trailing CR otherwise
    [IO.File]::WriteAllText((Join-Path $OutDir "SHA256SUMS.txt"), (($sums -join "`n") + "`n"), [Text.Encoding]::ASCII)
    Write-Host "packaged $zip ($ver)"
    if ($env:GITHUB_OUTPUT) {
        "zip=$zip" | Out-File -Append -Encoding utf8 $env:GITHUB_OUTPUT
        "version=$ver" | Out-File -Append -Encoding utf8 $env:GITHUB_OUTPUT
    }
} finally {
    Pop-Location
}
