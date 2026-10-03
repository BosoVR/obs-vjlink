$ErrorActionPreference = 'Stop'

$expectedTypes = [ordered]@{
    audio_tex        = 'texture2d'
    image            = 'texture2d'
    input_tex        = 'texture2d'
    prev_tex         = 'texture2d'
    resolution       = 'float2'
    time             = 'float'
    bands            = 'float4'
    bands_raw        = 'float4'
    chronotensity    = 'float4'
    beat_phase       = 'float'
    bpm              = 'float'
    beat_confidence  = 'float'
    onset_strength   = 'float'
    rms               = 'float'
    kick_onset       = 'float'
    snare_onset      = 'float'
    hat_onset        = 'float'
    beat_1_4         = 'float'
    beat_1_8         = 'float'
    beat_1_16        = 'float'
    beat_2_1         = 'float'
    beat_4_1         = 'float'
    beat_count       = 'float'
    palette_id       = 'float'
    quality          = 'float'
}

$effectRoot = Join-Path $PSScriptRoot '..\effects'
$failures = [System.Collections.Generic.List[string]]::new()

Get-ChildItem -LiteralPath $effectRoot -Recurse -Filter '*.effect' | ForEach-Object {
    $source = Get-Content -LiteralPath $_.FullName -Raw
    $relative = $_.FullName.Substring((Resolve-Path $effectRoot).Path.Length + 1).Replace('\', '/')

    foreach ($parameter in $expectedTypes.GetEnumerator()) {
        $declaration = [regex]::Match(
            $source,
            "(?m)^\s*uniform\s+(\w+)\s+$([regex]::Escape($parameter.Key))\s*(?:=\s*[^;]+)?;"
        )
        if ($declaration.Success -and $declaration.Groups[1].Value -ne $parameter.Value) {
            $failures.Add(
                "$relative declares '$($parameter.Key)' as $($declaration.Groups[1].Value); renderer ABI requires $($parameter.Value)"
            )
        }
    }
}

if ($failures.Count -gt 0) {
    throw "Effect standard-parameter ABI mismatch(es):`n- $($failures -join "`n- ")"
}

Write-Host 'All effect standard parameters match the renderer ABI'
