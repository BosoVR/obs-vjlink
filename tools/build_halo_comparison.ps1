$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Drawing.Common
$study = Join-Path (Split-Path $PSScriptRoot -Parent) 'halo-frame-study'
$pairs = @(
    @('frame-016.png', 'obs-current\obs-gif-600x240-0_5s.png'),
    @('frame-049.png', 'obs-current\obs-gif-600x240-1_5s.png'),
    @('frame-099.png', 'obs-current\obs-gif-600x240-3s.png'),
    @('frame-148.png', 'obs-current\obs-gif-600x240-4_5s.png')
)
$sheet = [System.Drawing.Bitmap]::new(1200, 960)
$graphics = [System.Drawing.Graphics]::FromImage($sheet)
try {
    $graphics.Clear([System.Drawing.Color]::Black)
    for ($i = 0; $i -lt $pairs.Count; $i++) {
        $reference = [System.Drawing.Image]::FromFile((Join-Path $study $pairs[$i][0]))
        $obs = [System.Drawing.Image]::FromFile((Join-Path $study $pairs[$i][1]))
        try {
            $graphics.DrawImage($reference, [System.Drawing.Rectangle]::new(0, $i * 240, 600, 240))
            $graphics.DrawImage($obs, [System.Drawing.Rectangle]::new(600, $i * 240, 600, 240))
        } finally {
            $reference.Dispose()
            $obs.Dispose()
        }
    }
    $path = Join-Path $study 'reference-vs-obs-halo-current.png'
    $sheet.Save($path, [System.Drawing.Imaging.ImageFormat]::Png)
    Get-Item $path | Select-Object FullName, Length
} finally {
    $graphics.Dispose()
    $sheet.Dispose()
}
