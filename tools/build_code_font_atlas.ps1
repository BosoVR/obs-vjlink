$ErrorActionPreference = 'Stop'
# Builds effects/assets/code_mono_atlas.png for the Code Orbit effect:
# printable ASCII 32..126 in one row, white monospace glyphs on black.
# Cell index = character code - 32; the shader samples the red channel.
Add-Type -AssemblyName System.Drawing

$cellW = 24
$cellH = 44
$count = 95
$out = Join-Path (Split-Path $PSScriptRoot -Parent) 'effects\assets\code_mono_atlas.png'

$bitmap = [System.Drawing.Bitmap]::new($cellW * $count, $cellH)
$graphics = [System.Drawing.Graphics]::FromImage($bitmap)
$font = [System.Drawing.Font]::new('Consolas', 34, [System.Drawing.FontStyle]::Regular,
                                   [System.Drawing.GraphicsUnit]::Pixel)
$format = [System.Drawing.StringFormat]::GenericTypographic
$format.Alignment = [System.Drawing.StringAlignment]::Center
$format.LineAlignment = [System.Drawing.StringAlignment]::Center
try {
    $graphics.Clear([System.Drawing.Color]::Black)
    $graphics.TextRenderingHint = [System.Drawing.Text.TextRenderingHint]::AntiAliasGridFit
    for ($i = 0; $i -lt $count; $i++) {
        $glyph = [string][char](32 + $i)
        $rect = [System.Drawing.RectangleF]::new($i * $cellW, 0, $cellW, $cellH)
        $graphics.DrawString($glyph, $font, [System.Drawing.Brushes]::White, $rect, $format)
    }
    $bitmap.Save($out, [System.Drawing.Imaging.ImageFormat]::Png)
    Get-Item $out | Select-Object FullName, Length
} finally {
    $font.Dispose()
    $graphics.Dispose()
    $bitmap.Dispose()
}
