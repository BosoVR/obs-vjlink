$ErrorActionPreference = 'Stop'

$effectPath = Join-Path $PSScriptRoot '..\effects\3d\hex_cell_reactor_3d.effect'
$source = Get-Content -LiteralPath $effectPath -Raw
$start = $source.IndexOf('float2 hex_coords(')
if ($start -lt 0) { throw 'hex_coords function not found' }

$braceStart = $source.IndexOf('{', $start)
$depth = 0
$end = -1
for ($i = $braceStart; $i -lt $source.Length; $i++) {
    if ($source[$i] -eq '{') { $depth++ }
    elseif ($source[$i] -eq '}') {
        $depth--
        if ($depth -eq 0) { $end = $i; break }
    }
}
if ($end -lt 0) { throw 'hex_coords function is unterminated' }

$function = $source.Substring($start, $end - $start + 1)
$hlsl = @"
$function
float4 main(float2 uv : TEXCOORD0) : SV_Target
{
    float2 id;
    float2 local = hex_coords(uv, id);
    return float4(local, id.x + id.y, 1.0);
}
"@

$fxc = 'C:\Program Files (x86)\Windows Kits\10\bin\10.0.26100.0\x64\fxc.exe'
if (-not (Test-Path -LiteralPath $fxc)) { throw "fxc.exe not found at $fxc" }

$tempDir = Join-Path ([System.IO.Path]::GetTempPath()) ('vjlink-shader-test-' + [guid]::NewGuid())
New-Item -ItemType Directory -Path $tempDir | Out-Null
try {
    $shaderPath = Join-Path $tempDir 'hex_test.hlsl'
    $outputPath = Join-Path $tempDir 'hex_test.cso'
    Set-Content -LiteralPath $shaderPath -Value $hlsl -Encoding ASCII
    & $fxc /nologo /T ps_5_0 /E main /Fo $outputPath $shaderPath
    if ($LASTEXITCODE -ne 0 -or -not (Test-Path -LiteralPath $outputPath)) {
        throw 'hex_coords failed real HLSL compilation'
    }
}
finally {
    if (Test-Path -LiteralPath $tempDir) {
        Remove-Item -LiteralPath $tempDir -Recurse -Force
    }
}
