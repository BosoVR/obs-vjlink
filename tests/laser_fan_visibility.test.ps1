$ErrorActionPreference = 'Stop'

$metadataPath = Join-Path $PSScriptRoot '..\effects_meta\laser_fan_rig_3d.json'
$metadata = Get-Content -LiteralPath $metadataPath -Raw | ConvertFrom-Json

function Get-Default([string]$id) {
    $param = $metadata.params | Where-Object { $_.id -eq $id } | Select-Object -First 1
    if (-not $param) { throw "laser_fan_rig_3d metadata is missing '$id'" }
    return [double]$param.default
}

$aspect = 16.0 / 9.0
$originX = (Get-Default 'origin_x') * $aspect
$originY = Get-Default 'origin_y'
$fanWidth = Get-Default 'fan_width'
$speed = Get-Default 'scan_speed'
$beamCount = [int](Get-Default 'beam_count')
$minimumHits = $beamCount

for ($step = 0; $step -le 120; $step++) {
    $time = $step / 10.0
    $hits = 0

    for ($i = 0; $i -lt $beamCount; $i++) {
        $fi = $i / [math]::Max($beamCount - 1, 1)
        $sweep = [math]::Sin($time * $speed + $fi * 2.0 * [math]::PI) * $fanWidth * 0.5
        $angle = [math]::PI * 0.5 + ($fi - 0.5) * $fanWidth + $sweep - 0.0375
        $dx = [math]::Cos($angle)
        $dy = [math]::Sin($angle)

        # Intersect the forward ray with the visible UV rectangle.
        $tMin = 0.0
        $tMax = [double]::PositiveInfinity
        foreach ($axis in 0, 1) {
            if ($axis -eq 0) {
                $origin = $originX; $direction = $dx; $low = 0.0; $high = $aspect
            } else {
                $origin = $originY; $direction = $dy; $low = 0.0; $high = 1.0
            }

            if ([math]::Abs($direction) -lt 1e-9) {
                if ($origin -lt $low -or $origin -gt $high) { $tMax = -1.0 }
            } else {
                $t1 = ($low - $origin) / $direction
                $t2 = ($high - $origin) / $direction
                if ($t1 -gt $t2) { $swap = $t1; $t1 = $t2; $t2 = $swap }
                $tMin = [math]::Max($tMin, $t1)
                $tMax = [math]::Min($tMax, $t2)
            }
        }

        if ($tMax -ge $tMin -and $tMax -ge 0.0) { $hits++ }
    }

    $minimumHits = [math]::Min($minimumHits, $hits)
    if ($hits -lt 3) {
        throw "Laser Fan Rig becomes visually empty at t=$time s: only $hits beams enter the frame"
    }
}

Write-Host "Laser Fan Rig keeps at least $minimumHits beams inside the frame for 12 seconds"
