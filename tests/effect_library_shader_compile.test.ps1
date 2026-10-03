$ErrorActionPreference = 'Stop'

$effectRoot = (Resolve-Path (Join-Path $PSScriptRoot '..\effects')).Path
$compilerTest = Join-Path $PSScriptRoot 'effect_shader_compile.test.ps1'
$failures = [System.Collections.Generic.List[string]]::new()
$compiled = 0

Get-ChildItem -LiteralPath $effectRoot -Recurse -Filter '*.effect' | Sort-Object FullName | ForEach-Object {
    $source = Get-Content -LiteralPath $_.FullName -Raw
    if ($source.IndexOf('technique Draw') -lt 0) {
        return
    }

    $relative = $_.FullName.Substring($effectRoot.Length + 1).Replace('\', '/')
    try {
        & $compilerTest -Effect $relative | Out-Null
        $compiled++
    }
    catch {
        $failures.Add("$relative :: $($_.Exception.Message)")
    }
}

if ($failures.Count -gt 0) {
    throw "$($failures.Count) of $($compiled + $failures.Count) Draw effects failed real HLSL compilation:`n- $($failures -join "`n- ")"
}

Write-Host "All $compiled Draw effects compiled successfully"
