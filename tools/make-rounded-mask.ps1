param(
    [int]$Width = 1920,
    [int]$Height = 1080,
    [int]$Radius = 48,
    [string]$OutFile = ""
)

$ErrorActionPreference = "Stop"
if ($Width -le 0 -or $Height -le 0) { throw "Width and Height must be positive" }
if ($Radius -lt 0) { throw "Radius must be >= 0" }
if (-not $OutFile) {
    $OutFile = Join-Path (Get-Location) "rounded_${Width}x${Height}_r${Radius}.png"
}

Add-Type -AssemblyName System.Drawing
$bmp = New-Object System.Drawing.Bitmap($Width, $Height, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
$g = [System.Drawing.Graphics]::FromImage($bmp)
try {
    $g.SmoothingMode = [System.Drawing.Drawing2D.SmoothingMode]::AntiAlias
    $g.Clear([System.Drawing.Color]::Transparent)
    $d = [Math]::Min($Radius * 2, [Math]::Min($Width, $Height))
    $path = New-Object System.Drawing.Drawing2D.GraphicsPath
    if ($d -le 0) {
        $path.AddRectangle((New-Object System.Drawing.Rectangle(0, 0, $Width, $Height)))
    } else {
        $path.AddArc(0, 0, $d, $d, 180, 90)
        $path.AddArc($Width - $d, 0, $d, $d, 270, 90)
        $path.AddArc($Width - $d, $Height - $d, $d, $d, 0, 90)
        $path.AddArc(0, $Height - $d, $d, $d, 90, 90)
        $path.CloseFigure()
    }
    $brush = New-Object System.Drawing.SolidBrush([System.Drawing.Color]::White)
    $g.FillPath($brush, $path)
    $brush.Dispose()
    $path.Dispose()

    $dir = Split-Path -Parent $OutFile
    if ($dir -and -not (Test-Path $dir)) { New-Item -ItemType Directory -Force -Path $dir | Out-Null }
    $bmp.Save($OutFile, [System.Drawing.Imaging.ImageFormat]::Png)
    Write-Host "Mask: $OutFile (${Width}x${Height}, radius $Radius)"
} finally {
    $g.Dispose()
    $bmp.Dispose()
}
