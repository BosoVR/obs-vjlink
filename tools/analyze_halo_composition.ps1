param([string]$ObsPrefix = 'obs-gif')
$ErrorActionPreference = 'Stop'
$study = Join-Path (Split-Path $PSScriptRoot -Parent) 'halo-frame-study'
$code = @'
using System;
using System.Drawing;
using System.Drawing.Imaging;
using System.IO;
using System.Runtime.InteropServices;
using System.Collections.Generic;

public static class HaloCompositionMetrics
{
    const int W = 600, H = 240, R = 6;

    static byte[] ReadGray(string path)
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
                int v = src[yy * W + xx];
                result = dilate ? Math.Max(result, v) : Math.Min(result, v);
            }
            dst[y * W + x] = (byte)result;
        }
        return dst;
    }

    public static string Analyze(string path)
    {
        var gray = ReadGray(path);
        var broad = Morph(Morph(Morph(Morph(gray, true, false), false, false),
                              true, true), false, true);
        var xs = new List<int>();
        var ys = new List<int>();
        var rows = new int[4];
        for (int y = 25; y < 220; y++)
        for (int x = 40; x < 560; x++) {
            int at = y * W + x;
            if (gray[at] < 110 || gray[at] - broad[at] < 40) continue;
            xs.Add(x);
            ys.Add(y);
            rows[Math.Min(3, (y - 25) / 49)]++;
        }
        if (xs.Count == 0) return "none";
        xs.Sort(); ys.Sort();
        int n = xs.Count;
        return string.Format("pixels={0} x10..90={1}..{2} y10..90={3}..{4} y_quartiles={5},{6},{7},{8}",
            n, xs[n / 10], xs[n * 9 / 10], ys[n / 10], ys[n * 9 / 10],
            rows[0], rows[1], rows[2], rows[3]);
    }
}
'@
Add-Type -TypeDefinition $code -ReferencedAssemblies @('System.Drawing.Common', 'System.Drawing.Primitives', 'System.Private.Windows.GdiPlus', 'System.Private.Windows.Core', 'System.Collections')
$pairs = @(
    @('016', '0_5'),
    @('049', '1_5'),
    @('099', '3'),
    @('148', '4_5')
)
foreach ($pair in $pairs) {
    $reference = Join-Path $study "frame-$($pair[0]).png"
    $obs = Join-Path $study "obs-current\$ObsPrefix-600x240-$($pair[1])s.png"
    Write-Output "frame=$($pair[0]) reference $([HaloCompositionMetrics]::Analyze($reference))"
    Write-Output "frame=$($pair[0]) obs       $([HaloCompositionMetrics]::Analyze($obs))"
}
