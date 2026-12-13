# Use the current preflight archive with an isolated, reusable Alpine installation.
param(
    [Parameter(Mandatory = $true)][string]$CacheRoot,
    [ValidateSet('x64', 'arm64')][string]$Architecture = 'x64'
)
$ErrorActionPreference = 'Stop'
$vmia = if ($Architecture -eq 'arm64') {
    Join-Path $PSScriptRoot 'vmia-windows-aarch64/vmia-arm64.exe'
} else {
    Join-Path $PSScriptRoot 'vmia-windows-x86_64/vmia.exe'
}
$env:VMIA_HOME = Join-Path $CacheRoot "blender-alpine-3.21-$Architecture-v1"
$ready = Join-Path $env:VMIA_HOME 'installed'
if (!(Test-Path -LiteralPath $ready -PathType Leaf)) {
    Write-Output 'Installing Alpine Blender for the Windows smoke test'
    New-Item -ItemType Directory -Path $env:VMIA_HOME -Force | Out-Null
    & $vmia shell -- apk add --no-cache blender-headless
    if ($LASTEXITCODE) { throw "Blender installation failed ($LASTEXITCODE)" }
    New-Item -ItemType File -Path $ready | Out-Null
}

$scene = Join-Path $PSScriptRoot 'blender'
$out = Join-Path $PSScriptRoot ('render-' + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $out | Out-Null
& $vmia shell --egress deny -v "${scene}:/scene:ro" -v "${out}:/out" -- `
    blender-headless -b --factory-startup -t 4 --python-exit-code 1 `
    -P /scene/scene.py -o '/out/frame_####' -f 1 -- --small
# Blender may write a valid frame before crashing during shutdown.
if ($LASTEXITCODE) { throw "Blender exited with status $LASTEXITCODE" }

Add-Type -AssemblyName System.Drawing
$frame = Join-Path $out 'frame_0001.png'
$image = [System.Drawing.Bitmap]::new($frame)
try {
    if ($image.RawFormat.Guid -ne [System.Drawing.Imaging.ImageFormat]::Png.Guid -or
        $image.Width -ne 96 -or $image.Height -ne 64) { throw 'Expected a 96x64 PNG' }
    if ($image.GetPixel(48, 32).ToArgb() -eq $image.GetPixel(0, 0).ToArgb()) {
        throw 'Expected the center tile to differ from the background'
    }
} finally {
    $image.Dispose()
}
Write-Output 'Blender CPU render passed (96x64 PNG, exit 0)'
