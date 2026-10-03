param([string]$ObsPrefix = 'obs-timeline32-orbit1_33', [switch]$Spatial,
      [string]$ReferenceGif = 'E:\Desktop\HALO SCREEN.gif')
$ErrorActionPreference = 'Stop'
$study = Join-Path (Split-Path $PSScriptRoot -Parent) 'halo-frame-study'
$code = @'
using System;
using System.Drawing;
using System.Drawing.Imaging;
using System.Runtime.InteropServices;
using System.Collections.Generic;

public static class HaloMotionAngle
{
    const int W = 600, H = 240, R = 6;

    static byte[] Gray(string path)
    {
        using (var image = Image.FromFile(path))
        using (var bitmap = new Bitmap(W, H, PixelFormat.Format32bppArgb)) {
            using (var graphics = Graphics.FromImage(bitmap))
                graphics.DrawImage(image, 0, 0, W, H);
            var data = bitmap.LockBits(new Rectangle(0, 0, W, H),
                                       ImageLockMode.ReadOnly,
                                       PixelFormat.Format32bppArgb);
            var bytes = new byte[data.Stride * H];
            Marshal.Copy(data.Scan0, bytes, 0, bytes.Length);
            var gray = new byte[W * H];
            for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++) {
                int at = y * data.Stride + x * 4;
                gray[y * W + x] = (byte)((bytes[at] * 11 +
                                         bytes[at + 1] * 59 +
                                         bytes[at + 2] * 30) / 100);
            }
            bitmap.UnlockBits(data);
            return gray;
        }
    }

    static byte[] Morph(byte[] src, bool horizontal, bool dilate)
    {
        var dst = new byte[src.Length];
        for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            int result = dilate ? 0 : 255;
            for (int d = -R; d <= R; d++) {
                int xx = horizontal ? Math.Max(0, Math.Min(W - 1, x + d)) : x;
                int yy = horizontal ? y : Math.Max(0, Math.Min(H - 1, y + d));
                int value = src[yy * W + xx];
                result = dilate ? Math.Max(result, value) : Math.Min(result, value);
            }
            dst[y * W + x] = (byte)result;
        }
        return dst;
    }

    public static string Analyze(string path)
    {
        var gray = Gray(path);
        var broad = Morph(Morph(Morph(Morph(gray, true, false), false, false),
                               true, true), false, true);
        double weight = 0, wx = 0, wy = 0, wxx = 0, wxy = 0;
        int count = 0;
        for (int y = 25; y < 210; y++)
        for (int x = 45; x < 555; x++) {
            if (x >= 260 && x <= 340) continue; // exclude the changing center logo
            int at = y * W + x;
            int detail = gray[at] - broad[at];
            if (gray[at] < 110 || detail < 40) continue;
            double w = Math.Min(detail, 160);
            weight += w;
            wx += w * x;
            wy += w * y;
            wxx += w * x * x;
            wxy += w * x * y;
            count++;
        }
        double variance = wxx - wx * wx / Math.Max(weight, 1);
        double covariance = wxy - wx * wy / Math.Max(weight, 1);
        double degrees = Math.Atan2(covariance, variance) * 180.0 / Math.PI;
        return string.Format(System.Globalization.CultureInfo.InvariantCulture,
            "{0:F2},{1}", degrees, count);
    }

    public static string Spatial(string path)
    {
        var gray = Gray(path);
        var broad = Morph(Morph(Morph(Morph(gray, true, false), false, false),
                               true, true), false, true);
        var xs = new List<int>();
        var ys = new List<int>();
        long totalX = 0, totalY = 0;
        for (int y = 25; y < 210; y++)
        for (int x = 45; x < 555; x++) {
            if (x >= 260 && x <= 340) continue;
            int at = y * W + x;
            if (gray[at] < 110 || gray[at] - broad[at] < 40) continue;
            xs.Add(x); ys.Add(y);
            totalX += x; totalY += y;
        }
        if (xs.Count == 0) return "0,0,0,0,0,0,0";
        xs.Sort(); ys.Sort();
        int n = xs.Count;
        return string.Format(System.Globalization.CultureInfo.InvariantCulture,
            "{0},{1},{2},{3},{4:F1},{5:F1},{6}",
            xs[n / 10], xs[n * 9 / 10], ys[n / 10], ys[n * 9 / 10],
            (double)totalX / n, (double)totalY / n, n);
    }
}
'@
Add-Type -TypeDefinition $code -ReferencedAssemblies @('System.Drawing.Common', 'System.Drawing.Primitives', 'System.Private.Windows.GdiPlus', 'System.Private.Windows.Core', 'System.Collections')
$gif = [System.Drawing.Image]::FromFile($ReferenceGif)
try {
    $frameCount = $gif.GetFrameCount([System.Drawing.Imaging.FrameDimension]::Time)
    $delayBytes = $gif.GetPropertyItem(0x5100).Value
    $frameStarts = [double[]]::new($frameCount)
    $elapsed = 0.0
    for ($frameIndex = 0; $frameIndex -lt $frameCount; $frameIndex++) {
        $frameStarts[$frameIndex] = $elapsed
        $elapsed += [BitConverter]::ToInt32($delayBytes, $frameIndex * 4) / 100.0
    }
} finally {
    $gif.Dispose()
}
if ($Spatial) {
    Write-Output 'time_s,reference_x10,reference_x90,reference_y10,reference_y90,reference_mean_x,reference_mean_y,reference_pixels,obs_x10,obs_x90,obs_y10,obs_y90,obs_mean_x,obs_mean_y,obs_pixels'
} else {
    Write-Output 'time_s,reference_axis_deg,reference_pixels,obs_axis_deg,obs_pixels'
}
for ($i = 0; $i -lt 32; $i++) {
    $time = [Math]::Round(0.07 + $i * 0.148, 2)
    $frame = 0
    while ($frame + 1 -lt $frameCount -and $frameStarts[$frame + 1] -le $time) {
        $frame++
    }
    $reference = Join-Path $study ('frame-{0:D3}.png' -f $frame)
    $timePart = $time.ToString('0.##', [System.Globalization.CultureInfo]::InvariantCulture).Replace('.', '_')
    $obs = Join-Path $study "obs-current\$ObsPrefix-600x240-$($timePart)s.png"
    $timeText = $time.ToString('F2', [System.Globalization.CultureInfo]::InvariantCulture)
    if ($Spatial) {
        Write-Output "$timeText,$([HaloMotionAngle]::Spatial($reference)),$([HaloMotionAngle]::Spatial($obs))"
    } else {
        Write-Output "$timeText,$([HaloMotionAngle]::Analyze($reference)),$([HaloMotionAngle]::Analyze($obs))"
    }
}
