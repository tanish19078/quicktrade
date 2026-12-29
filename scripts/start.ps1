param(
  [int]$Port = 8080,
  [string]$Bind = "127.0.0.1",
  [string]$WebDir = "",
  [switch]$NoBrowser
)

$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent $PSScriptRoot
Set-Location $Root

if (Test-Path "C:\msys64\ucrt64\bin") {
  $env:PATH = "C:\msys64\ucrt64\bin;C:\msys64\usr\bin;" + $env:PATH
}

$Bin = Join-Path $Root "build\apps\agent\quicktrade_agent.exe"
if (-not (Test-Path $Bin)) {
  Write-Host "Building quicktrade_agent (Release)..."
  cmake -B build -S . -G Ninja -DCMAKE_BUILD_TYPE=Release -DQUICKTRADE_WERROR=ON
  if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
  cmake --build build -j 4 --target quicktrade_agent
  if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
}

$Url = "http://${Bind}:${Port}/"
if (-not $NoBrowser) {
  Start-Job -ScriptBlock {
    param($u)
    Start-Sleep -Milliseconds 700
    Start-Process $u
  } -ArgumentList $Url | Out-Null
}

$ArgsList = @("--serve", "--bind", $Bind, "--port", "$Port")
if ($WebDir) {
  $ArgsList += @("--web-dir", $WebDir)
}

Write-Host "Launching QuickTrade Bloomberg-Style Control Terminal at $Url (Hyperliquid Mainnet public feeds, Mainnet exec locked)"
& $Bin @ArgsList
