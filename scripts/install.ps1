# Install the latest (or specified) Tamarin prebuilt release on Windows.
param(
    [string]$Version = $(if ($env:TAMARIN_VERSION) { $env:TAMARIN_VERSION } else { "latest" }),
    [string]$Prefix  = $(if ($env:TAMARIN_PREFIX)  { $env:TAMARIN_PREFIX }  else { "$env:USERPROFILE\.tamarin" })
)

$ErrorActionPreference = "Stop"
$Repo = "ReasonableExcuses/Tamarin"
$Asset = "tamarin-windows-x86_64"
$BaseUrl = if ($Version -eq "latest") {
    "https://github.com/$Repo/releases/latest/download"
} else {
    "https://github.com/$Repo/releases/download/$Version"
}

$TmpDir = Join-Path ([System.IO.Path]::GetTempPath()) ("tamarin_install_" + [Guid]::NewGuid().ToString("N"))
New-Item -ItemType Directory -Force -Path $TmpDir | Out-Null

try {
    $ZipPath = Join-Path $TmpDir "$Asset.zip"
    $ShaPath = Join-Path $TmpDir "$Asset.zip.sha256"

    Write-Host "Downloading $Asset.zip from $BaseUrl..."
    Invoke-WebRequest -Uri "$BaseUrl/$Asset.zip" -OutFile $ZipPath
    Invoke-WebRequest -Uri "$BaseUrl/$Asset.zip.sha256" -OutFile $ShaPath

    $Expected = (Get-Content $ShaPath -Raw).Trim().Split()[0].ToLower()
    $Actual = (Get-FileHash $ZipPath -Algorithm SHA256).Hash.ToLower()
    if ($Expected -ne $Actual) {
        throw "SHA-256 mismatch! Expected $Expected, got $Actual"
    }

    Expand-Archive -Path $ZipPath -DestinationPath $TmpDir -Force
    New-Item -ItemType Directory -Force -Path $Prefix | Out-Null
    if (Test-Path "$Prefix\bin") { Remove-Item -Recurse -Force "$Prefix\bin" }
    if (Test-Path "$Prefix\lib") { Remove-Item -Recurse -Force "$Prefix\lib" }
    Move-Item (Join-Path $TmpDir "$Asset\bin") (Join-Path $Prefix "bin")
    Move-Item (Join-Path $TmpDir "$Asset\lib") (Join-Path $Prefix "lib")

    Write-Host "Installed Tamarin to $Prefix"
    Write-Host "Add to PATH: `$env:Path = '$Prefix\bin;' + `$env:Path"
} finally {
    if (Test-Path $TmpDir) { Remove-Item -Recurse -Force $TmpDir }
}
