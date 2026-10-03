$ErrorActionPreference = 'Stop'
$study = Join-Path (Split-Path $PSScriptRoot -Parent) 'halo-frame-study'
$code = @'
using System;
using System.Drawing;
using System.Drawing.Imaging;
using System.IO;
using System.Runtime.InteropServices;

public static class HaloSmokeAtlas
{
    const int W = 600, H = 240, Slices = 16, Radius = 6;

    static byte[] Morph(byte[] src, bool horizontal, bool dilate)
    {
        var dst = new byte[src.Length];
        for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            int result = dilate ? 0 : 255;
            for (int d = -Radius; d <= Radius; d++) {
                int xx = horizontal ? Math.Max(0, Math.Min(W - 1, x + d)) : x;
                int yy = horizontal ? y : Math.Max(0, Math.Min(H - 1, y + d));
                int v = src[yy * W + xx];
                result = dilate ? Math.Max(result, v) : Math.Min(result, v);
            }
            dst[y * W + x] = (byte)result;
        }
        return dst;
    }

    static byte[] Open(byte[] src)
    {
        var opened = Morph(Morph(Morph(Morph(src, true, false), false, false),
                                true, true), false, true);
        return Blur(Blur(opened, true), false);
    }

    static byte[] Blur(byte[] src, bool horizontal)
    {
        const int radius = 3;
        var dst = new byte[src.Length];
        for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            int sum = 0;
            for (int d = -radius; d <= radius; d++) {
                int xx = horizontal ? Math.Max(0, Math.Min(W - 1, x + d)) : x;
                int yy = horizontal ? y : Math.Max(0, Math.Min(H - 1, y + d));
                sum += src[yy * W + xx];
            }
            dst[y * W + x] = (byte)(sum / (radius * 2 + 1));
        }
        return dst;
    }

    static byte[] ReadGray(string path)
    {
        using (var image = Image.FromFile(path))
        using (var bitmap = new Bitmap(W, H, PixelFormat.Format32bppArgb)) {
            using (var graphics = Graphics.FromImage(bitmap))
                graphics.DrawImage(image, 0, 0, W, H);
            var rect = new Rectangle(0, 0, W, H);
            var data = bitmap.LockBits(rect, ImageLockMode.ReadOnly,
                                       PixelFormat.Format32bppArgb);
            var bytes = new byte[data.Stride * H];
            Marshal.Copy(data.Scan0, bytes, 0, bytes.Length);
            bitmap.UnlockBits(data);
            var gray = new byte[W * H];
            for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++) {
                int at = y * data.Stride + x * 4;
                gray[y * W + x] = (byte)((bytes[at] * 11 +
                                         bytes[at + 1] * 59 +
                                         bytes[at + 2] * 30) / 100);
            }
            return gray;
        }
    }

    static void WriteGray(byte[] gray, string path, int height)
    {
        using (var bitmap = new Bitmap(W, height, PixelFormat.Format32bppArgb)) {
            var rect = new Rectangle(0, 0, W, height);
            var data = bitmap.LockBits(rect, ImageLockMode.WriteOnly,
                                       PixelFormat.Format32bppArgb);
            var bytes = new byte[data.Stride * height];
            for (int y = 0; y < height; y++)
            for (int x = 0; x < W; x++) {
                int at = y * data.Stride + x * 4;
                byte value = gray[y * W + x];
                bytes[at] = bytes[at + 1] = bytes[at + 2] = value;
                bytes[at + 3] = 255;
            }
            Marshal.Copy(bytes, 0, data.Scan0, bytes.Length);
            bitmap.UnlockBits(data);
            bitmap.Save(path, ImageFormat.Png);
        }
    }

    public static void Build(string study)
    {
        var atlas = new byte[W * H * Slices];
        for (int slice = 0; slice < Slices; slice++) {
            int frame = (int)Math.Round(slice * 157.0 / (Slices - 1));
            var path = Path.Combine(study, "frame-" + frame.ToString("000") + ".png");
            var smoke = Open(ReadGray(path));
            Buffer.BlockCopy(smoke, 0, atlas, slice * W * H, smoke.Length);
            if (slice == 5 || slice == 10)
                WriteGray(smoke, Path.Combine(study, "smoke-open-" + frame.ToString("000") + ".png"), H);
        }
        WriteGray(atlas, Path.Combine(study, "halo-smoke-atlas-experiment.png"), H * Slices);
    }
}
'@
Add-Type -TypeDefinition $code -ReferencedAssemblies @('System.Drawing.Common', 'System.Drawing.Primitives', 'System.Private.Windows.GdiPlus', 'System.Private.Windows.Core')
[HaloSmokeAtlas]::Build($study)
Get-Item (Join-Path $study 'halo-smoke-atlas-experiment.png') | Select-Object FullName,Length
