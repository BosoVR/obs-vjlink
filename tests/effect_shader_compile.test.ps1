param(
    [Parameter(Mandatory = $true)]
    [string]$Effect,

    [string]$EntryPoint
)

$ErrorActionPreference = 'Stop'

$effectPath = Join-Path $PSScriptRoot (Join-Path '..\effects' $Effect)
if (-not (Test-Path -LiteralPath $effectPath)) {
    throw "Effect file not found: $effectPath"
}

$source = Get-Content -LiteralPath $effectPath -Raw
$techniqueStart = $source.IndexOf('technique Draw')
if ($techniqueStart -lt 0) {
    throw "$Effect Draw technique not found"
}

if ([string]::IsNullOrWhiteSpace($EntryPoint)) {
    $technique = $source.Substring($techniqueStart)
    $pixelShader = [regex]::Match($technique, 'pixel_shader\s*=\s*(\w+)\s*\(')
    if (-not $pixelShader.Success) {
        throw "$Effect pixel shader entry point not found"
    }
    $EntryPoint = $pixelShader.Groups[1].Value
}

$hlsl = $source.Substring(0, $techniqueStart)
$hlsl = [regex]::Replace($hlsl, '(?m)^uniform\s+texture2d\s+(\w+)\s*;', 'Texture2D $1;')
$hlsl = [regex]::Replace($hlsl, '(?m)^(uniform\s+float(?:\d(?:x\d)?)?\s+\w+)\s*=\s*[^;]+;', '$1;')
$hlsl = [regex]::Replace($hlsl, '(?m)^uniform\s+', '')
$hlsl = [regex]::Replace($hlsl, 'sampler_state\s+(\w+)\s*\{[^}]+\};', 'SamplerState $1;')
$hlsl = $hlsl.Replace(': TARGET', ': SV_Target')
$hlsl = $hlsl.Replace(': POSITION', ': SV_Position')

$fxc = 'C:\Program Files (x86)\Windows Kits\10\bin\10.0.26100.0\x64\fxc.exe'
if (-not (Test-Path -LiteralPath $fxc)) {
    throw "fxc.exe not found at $fxc"
}

$safeName = [System.IO.Path]::GetFileNameWithoutExtension($Effect)
$tempDir = Join-Path ([System.IO.Path]::GetTempPath()) ('vjlink-effect-compile-' + [guid]::NewGuid())
New-Item -ItemType Directory -Path $tempDir | Out-Null
try {
    $shaderPath = Join-Path $tempDir ($safeName + '.hlsl')
    $outputPath = Join-Path $tempDir ($safeName + '.cso')
    $stdoutPath = Join-Path $tempDir 'fxc.stdout.txt'
    $stderrPath = Join-Path $tempDir 'fxc.stderr.txt'
    Set-Content -LiteralPath $shaderPath -Value $hlsl -Encoding ASCII

    $arguments = @(
        '/nologo', '/O1', '/T', 'ps_5_0', '/E', $EntryPoint,
        '/Fo', ('"' + $outputPath + '"'), ('"' + $shaderPath + '"')
    )
    $compiler = Start-Process -FilePath $fxc -ArgumentList $arguments -NoNewWindow -PassThru `
        -RedirectStandardOutput $stdoutPath -RedirectStandardError $stderrPath
    $compiler.WaitForExit()

    $details = (Get-Content -LiteralPath $stdoutPath -Raw) + (Get-Content -LiteralPath $stderrPath -Raw)
    if (-not (Test-Path -LiteralPath $outputPath) -or $details -match '(?m)\berror X\d+:') {
        throw "$Effect pixel shader '$EntryPoint' failed real HLSL compilation:`n$details"
    }

    Write-Host "$Effect pixel shader '$EntryPoint' compiled successfully"
}
finally {
    if (Test-Path -LiteralPath $tempDir) {
        Remove-Item -LiteralPath $tempDir -Recurse -Force
    }
}
