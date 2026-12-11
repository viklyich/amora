$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot
$output = Join-Path $PSScriptRoot 'output'
$stage = Join-Path $output 'stage'
$env:PATH = "$root\tools\cmake\bin;$root\tools\innosetup;$env:PATH"

function Step {
    $command, $arguments = $args
    & $command @arguments
    if ($LASTEXITCODE) { throw "$command failed" }
}

Push-Location "$root\amora"
try {
    Step cmake --preset windows-release
    Step cmake --build --preset windows-release
    if (Test-Path $stage) { Remove-Item -Recurse $stage }
    Step cmake --install out/release --prefix $stage
} finally {
    Pop-Location
}

Add-Type -AssemblyName System.Drawing
$icon = [IO.File]::ReadAllBytes((Join-Path $root "amora/res/amora.ico"))
$entry = 6 + 16 * ([BitConverter]::ToUInt16($icon, 4) - 1)
$frame = New-Object IO.MemoryStream($icon, [BitConverter]::ToInt32($icon, $entry + 12), [BitConverter]::ToInt32($icon, $entry + 8))
$artwork = [Drawing.Image]::FromStream($frame)
foreach ($image in @(@{ Name = 'wizard'; Width = 240; Height = 459; Size = 176 }, @{ Name = 'wizard-small'; Width = 147; Height = 147; Size = 131 })) {
    $bitmap = New-Object Drawing.Bitmap $image.Width, $image.Height
    $canvas = [Drawing.Graphics]::FromImage($bitmap)
    $canvas.InterpolationMode = 'HighQualityBicubic'
    $canvas.PixelOffsetMode = 'HighQuality'
    $canvas.DrawImage($artwork, ($image.Width - $image.Size) / 2, ($image.Height - $image.Size) / 2, $image.Size, $image.Size)
    $canvas.Dispose()
    $bitmap.Save("$output\$($image.Name).png", [Drawing.Imaging.ImageFormat]::Png)
    $bitmap.Dispose()
}

Step ISCC --quiet "$PSScriptRoot\amora.iss"
Get-ChildItem "$output\*-setup.exe" | Get-FileHash | ForEach-Object { "{0}  {1}" -f $_.Hash.ToLower(), (Split-Path -Leaf $_.Path) }
