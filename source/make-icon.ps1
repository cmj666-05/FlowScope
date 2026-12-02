param(
    [Parameter(Mandatory)][string]$Path,
    [string]$SourcePng = ''
)
$ErrorActionPreference = 'Stop'
if ($PSVersionTable.PSEdition -eq 'Desktop') {
    Add-Type -AssemblyName System.Drawing
} else {
    Add-Type -AssemblyName System.Drawing.Common
}

if (-not $SourcePng) {
    $baseDir = if ($PSScriptRoot) { $PSScriptRoot } else { (Get-Location).Path }
    $SourcePng = Join-Path $baseDir 'app_icon.png'
}
$fullSrc = [IO.Path]::GetFullPath($SourcePng)
if (-not (Test-Path -LiteralPath $fullSrc)) {
    throw "Source icon PNG not found: $fullSrc"
}

$sizes = @(16, 24, 32, 48, 64, 128, 256)
$images = @()
$srcBmp = [Drawing.Bitmap]::new($fullSrc)
try {
    foreach ($sz in $sizes) {
        $dst = [Drawing.Bitmap]::new($sz, $sz, [Drawing.Imaging.PixelFormat]::Format32bppArgb)
        $g = [Drawing.Graphics]::FromImage($dst)
        try {
            $g.Clear([Drawing.Color]::Transparent)
            $g.SmoothingMode = [Drawing.Drawing2D.SmoothingMode]::HighQuality
            $g.InterpolationMode = [Drawing.Drawing2D.InterpolationMode]::HighQualityBicubic
            $g.PixelOffsetMode = [Drawing.Drawing2D.PixelOffsetMode]::HighQuality
            $g.CompositingQuality = [Drawing.Drawing2D.CompositingQuality]::HighQuality
            $ia = [Drawing.Imaging.ImageAttributes]::new()
            try {
                $ia.SetWrapMode([Drawing.Drawing2D.WrapMode]::TileFlipXY)
                $g.DrawImage(
                    $srcBmp,
                    [Drawing.Rectangle]::new(0, 0, $sz, $sz),
                    0, 0, $srcBmp.Width, $srcBmp.Height,
                    [Drawing.GraphicsUnit]::Pixel,
                    $ia
                )
            } finally {
                $ia.Dispose()
            }
        } finally {
            $g.Dispose()
        }
        $ms = [IO.MemoryStream]::new()
        try {
            $dst.Save($ms, [Drawing.Imaging.ImageFormat]::Png)
            $images += [pscustomobject]@{ Size = $sz; Bytes = $ms.ToArray() }
        } finally {
            $ms.Dispose()
            $dst.Dispose()
        }
    }
} finally {
    $srcBmp.Dispose()
}

$fullOut = [IO.Path]::GetFullPath($Path)
$parentDir = [IO.Path]::GetDirectoryName($fullOut)
if ($parentDir -and -not (Test-Path -LiteralPath $parentDir)) {
    $null = New-Item -ItemType Directory -Force -Path $parentDir
}
$file = [IO.File]::Create($fullOut)
$writer = [IO.BinaryWriter]::new($file)
try {
    $writer.Write([uint16]0)
    $writer.Write([uint16]1)
    $writer.Write([uint16]$images.Count)
    $offset = 6 + 16 * $images.Count
    foreach ($img in $images) {
        $dimByte = if ($img.Size -ge 256) { [byte]0 } else { [byte]$img.Size }
        $writer.Write($dimByte)
        $writer.Write($dimByte)
        $writer.Write([uint16]0)
        $writer.Write([uint16]1)
        $writer.Write([uint16]32)
        $writer.Write([uint32]$img.Bytes.Length)
        $writer.Write([uint32]$offset)
        $offset += $img.Bytes.Length
    }
    foreach ($img in $images) {
        $writer.Write([byte[]]$img.Bytes)
    }
} finally {
    $writer.Dispose()
}
