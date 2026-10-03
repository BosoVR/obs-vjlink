$ErrorActionPreference = 'Stop'

$effectPath = Join-Path $PSScriptRoot '..\effects\geometric\screen_ring.effect'
$source = Get-Content -LiteralPath $effectPath -Raw

# OBS effect files are HLSL-like. Convert only the OBS effect wrappers so the
# real pixel shader can be compiled by the same Windows HLSL compiler family.
$techniqueStart = $source.IndexOf('technique Draw')
if ($techniqueStart -lt 0) { throw 'screen_ring Draw technique not found' }
$hlsl = $source.Substring(0, $techniqueStart)
$hlsl = [regex]::Replace($hlsl, '(?m)^uniform\s+texture2d\s+(\w+)\s*;', 'Texture2D $1;')
$hlsl = [regex]::Replace($hlsl, '(?m)^(uniform\s+float(?:\d(?:x\d)?)?\s+\w+)\s*=\s*[^;]+;', '$1;')
$hlsl = [regex]::Replace($hlsl, '(?m)^uniform\s+', '')
$hlsl = [regex]::Replace($hlsl, 'sampler_state\s+texSampler\s*\{[^}]+\};', 'SamplerState texSampler;')
$hlsl = $hlsl.Replace(': TARGET', ': SV_Target')
$hlsl = $hlsl.Replace(': POSITION', ': SV_Position')

$fxc = 'C:\Program Files (x86)\Windows Kits\10\bin\10.0.26100.0\x64\fxc.exe'
if (-not (Test-Path -LiteralPath $fxc)) { throw "fxc.exe not found at $fxc" }

$tempDir = Join-Path ([System.IO.Path]::GetTempPath()) ('vjlink-screen-ring-test-' + [guid]::NewGuid())
New-Item -ItemType Directory -Path $tempDir | Out-Null
try {
    $shaderPath = Join-Path $tempDir 'screen_ring.hlsl'
    $outputPath = Join-Path $tempDir 'screen_ring.cso'
    $stdoutPath = Join-Path $tempDir 'fxc.stdout.txt'
    $stderrPath = Join-Path $tempDir 'fxc.stderr.txt'
    Set-Content -LiteralPath $shaderPath -Value $hlsl -Encoding ASCII

    $arguments = @(
        '/nologo', '/O1', '/T', 'ps_5_0', '/E', 'PSHaloTextLogoTunnel',
        '/Fo', ('"' + $outputPath + '"'), ('"' + $shaderPath + '"')
    )
    $timer = [System.Diagnostics.Stopwatch]::StartNew()
    $compiler = Start-Process -FilePath $fxc -ArgumentList $arguments -NoNewWindow -PassThru `
        -RedirectStandardOutput $stdoutPath -RedirectStandardError $stderrPath
    if (-not $compiler.WaitForExit(5000)) {
        Stop-Process -Id $compiler.Id -Force
        throw 'screen_ring main pixel shader exceeded the 5 second compiler budget'
    }
    $timer.Stop()

    $details = (Get-Content -LiteralPath $stdoutPath -Raw) + (Get-Content -LiteralPath $stderrPath -Raw)
    if (-not (Test-Path -LiteralPath $outputPath) -or $details -match '(?m)\berror X\d+:') {
        throw "screen_ring main pixel shader failed real HLSL compilation:`n$details"
    }

    Write-Host ('screen_ring main pixel shader compiled in {0:N2}s' -f $timer.Elapsed.TotalSeconds)

    $meshOutput = Join-Path $tempDir 'screen_ring_mesh.cso'
    $meshArguments = @(
        '/nologo', '/O1', '/T', 'ps_5_0', '/E', 'PSHaloTextLogoTunnelMesh',
        '/Fo', ('"' + $meshOutput + '"'), ('"' + $shaderPath + '"')
    )
    $meshCompiler = Start-Process -FilePath $fxc -ArgumentList $meshArguments -NoNewWindow -PassThru `
        -RedirectStandardOutput $stdoutPath -RedirectStandardError $stderrPath
    if (-not $meshCompiler.WaitForExit(5000)) {
        Stop-Process -Id $meshCompiler.Id -Force
        throw 'screen_ring mesh pixel shader exceeded the 5 second compiler budget'
    }
    $meshDetails = (Get-Content -LiteralPath $stdoutPath -Raw) + (Get-Content -LiteralPath $stderrPath -Raw)
    if (-not (Test-Path -LiteralPath $meshOutput) -or $meshDetails -match '(?m)\berror X\d+:') {
        throw "screen_ring mesh pixel shader failed real HLSL compilation:`n$meshDetails"
    }
    Write-Host 'screen_ring mesh pixel shader compiled'
}
finally {
    if (Test-Path -LiteralPath $tempDir) {
        Remove-Item -LiteralPath $tempDir -Recurse -Force
    }
}
