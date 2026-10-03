$ErrorActionPreference = 'Stop'

$effectPath = Join-Path $PSScriptRoot '..\effects\3d\laser_fan_rig_3d.effect'
$source = Get-Content -LiteralPath $effectPath -Raw

$techniqueStart = $source.IndexOf('technique Draw')
if ($techniqueStart -lt 0) { throw 'laser_fan_rig_3d Draw technique not found' }
$hlsl = $source.Substring(0, $techniqueStart)
$hlsl = [regex]::Replace($hlsl, '(?m)^uniform\s+texture2d\s+(\w+)\s*;', 'Texture2D $1;')
$hlsl = [regex]::Replace($hlsl, '(?m)^(uniform\s+float(?:\d(?:x\d)?)?\s+\w+)\s*=\s*[^;]+;', '$1;')
$hlsl = [regex]::Replace($hlsl, '(?m)^uniform\s+', '')
$hlsl = [regex]::Replace($hlsl, 'sampler_state\s+texSampler\s*\{[^}]+\};', 'SamplerState texSampler;')
$hlsl = $hlsl.Replace(': TARGET', ': SV_Target')
$hlsl = $hlsl.Replace(': POSITION', ': SV_Position')

$fxc = 'C:\Program Files (x86)\Windows Kits\10\bin\10.0.26100.0\x64\fxc.exe'
if (-not (Test-Path -LiteralPath $fxc)) { throw "fxc.exe not found at $fxc" }

$tempDir = Join-Path ([System.IO.Path]::GetTempPath()) ('vjlink-laser-fan-test-' + [guid]::NewGuid())
New-Item -ItemType Directory -Path $tempDir | Out-Null
try {
    $shaderPath = Join-Path $tempDir 'laser_fan_rig_3d.hlsl'
    $outputPath = Join-Path $tempDir 'laser_fan_rig_3d.cso'
    $stdoutPath = Join-Path $tempDir 'fxc.stdout.txt'
    $stderrPath = Join-Path $tempDir 'fxc.stderr.txt'
    Set-Content -LiteralPath $shaderPath -Value $hlsl -Encoding ASCII

    $arguments = @(
        '/nologo', '/O1', '/T', 'ps_5_0', '/E', 'PLaserFan',
        '/Fo', ('"' + $outputPath + '"'), ('"' + $shaderPath + '"')
    )
    $compiler = Start-Process -FilePath $fxc -ArgumentList $arguments -NoNewWindow -PassThru `
        -RedirectStandardOutput $stdoutPath -RedirectStandardError $stderrPath
    $compiler.WaitForExit()

    $details = (Get-Content -LiteralPath $stdoutPath -Raw) + (Get-Content -LiteralPath $stderrPath -Raw)
    if (-not (Test-Path -LiteralPath $outputPath) -or $details -match '(?m)\berror X\d+:') {
        throw "laser_fan_rig_3d pixel shader failed real HLSL compilation:`n$details"
    }

    Write-Host 'laser_fan_rig_3d pixel shader compiled successfully'
}
finally {
    if (Test-Path -LiteralPath $tempDir) {
        Remove-Item -LiteralPath $tempDir -Recurse -Force
    }
}
