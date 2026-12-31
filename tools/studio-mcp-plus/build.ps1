# Builds the front layer and puts the package in dist\studio-mcp-plus:
#   studio-mcp-plus.exe       this folder's program (the only .exe: ModNest points Claude at it)
#   studio-mcp-plus-core.bin  the server itself, unchanged from the 0.3.2 release (its source isn't in this repo)
$ErrorActionPreference = 'Stop'
$root = Split-Path (Split-Path $PSScriptRoot -Parent) -Parent
$out = Join-Path $root 'dist\studio-mcp-plus'
$work = Join-Path ([IO.Path]::GetTempPath()) 'studio-mcp-plus-build'
New-Item -ItemType Directory -Force $out, $work | Out-Null

$zip = Join-Path $work 'core.zip'
[Net.ServicePointManager]::SecurityProtocol = 'Tls12'
Invoke-WebRequest 'https://github.com/104316stu/modnest/releases/download/studio-mcp-plus-0.3.2/studio-mcp-plus-0.3.2.zip' -OutFile $zip -UseBasicParsing
if ((Get-FileHash $zip).Hash -ne '4f111feb1b8e0e38a3ffacb6e4f86557958964448f16e51bdbbe2d4297c942b1') { throw 'The 0.3.2 download has the wrong checksum.' }
Expand-Archive $zip $work -Force
Copy-Item (Join-Path $work 'studio-mcp-plus.exe') (Join-Path $out 'studio-mcp-plus-core.bin') -Force

$env:CARGO_TARGET_DIR = Join-Path $work 'target'
$env:RUSTFLAGS = "--remap-path-prefix=$env:USERPROFILE=~"
cargo build --release --locked --manifest-path (Join-Path $PSScriptRoot 'Cargo.toml')
if ($LASTEXITCODE) { throw 'cargo build failed' }
Copy-Item (Join-Path $env:CARGO_TARGET_DIR 'release\studio-mcp-plus.exe') $out -Force
Get-ChildItem $out
