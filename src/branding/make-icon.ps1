# Draws the Argon mark and writes every raster Argon needs: the Windows icons
# (.ico) and the PNGs the browser shows (about dialog, identity box, favicons).
#
# The mark: a smoked-glass core with one orbit around it. The orbit passes
# behind the core (you see it faintly through the frosted glass) and in front
# of it, where the electron sits, trailing a fading tail. It is the tab-loading
# animation, standing still. The private-window variant is the same mark with
# the colours inverted: a pale frosted core and a dark orbit.
#
# Everything is computed per pixel with supersampling, so each size is drawn
# from the same geometry rather than scaled; small sizes get thicker lines.
param(
    [Parameter(Mandatory = $true)][string]$OutDir
)
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Drawing

if (-not ('ArgonArt' -as [type])) {
    Add-Type -ReferencedAssemblies System.Drawing -TypeDefinition @'
using System;

public static class ArgonArt {
    struct C { public double R, G, B, A; }   // premultiplied

    static C Col(double r, double g, double b, double a) {
        return new C { R = r * a, G = g * a, B = b * a, A = a };
    }
    static C Over(C top, C under) {
        double k = 1 - top.A;
        return new C { R = top.R + under.R * k, G = top.G + under.G * k, B = top.B + under.B * k, A = top.A + under.A * k };
    }
    static double Lerp(double a, double b, double t) { return a + (b - a) * t; }
    static double Clamp01(double v) { return v < 0 ? 0 : v > 1 ? 1 : v; }
    static double Smooth(double e0, double e1, double x) {
        double t = Clamp01((x - e0) / (e1 - e0));
        return t * t * (3 - 2 * t);
    }

    // Geometry, in units of the icon's width.
    const double Cx = 0.5, Cy = 0.5;          // centre of core and orbit
    const double Rs = 0.305;                  // core radius
    const double Ra = 0.468, Rb = 0.150;      // orbit semi-axes
    const double Tilt = -26 * Math.PI / 180;  // orbit tilt (right end up)
    const double Head = 62 * Math.PI / 180;   // electron position: in front of the core, lower right

    // Closest point on the ellipse (local frame) to (x, y): returns the angle.
    static double ClosestAngle(double x, double y) {
        double t = Math.Atan2(Ra * y, Rb * x);
        for (int i = 0; i < 6; i++) {
            double s = Math.Sin(t), c = Math.Cos(t);
            double f = (Ra * Ra - Rb * Rb) * s * c - x * Ra * s + y * Rb * c;
            double df = (Ra * Ra - Rb * Rb) * (c * c - s * s) - x * Ra * c - y * Rb * s;
            if (Math.Abs(df) < 1e-12) break;
            t -= f / df;
        }
        return t;
    }

    // Brightness of the orbit at angle t: a faint full ring (a closed shell),
    // plus the comet tail behind the electron.
    static double Tail(double t) {
        double d = t - Head;                       // distance behind the head (it moves right, along the front)
        d = d % (2 * Math.PI); if (d < 0) d += 2 * Math.PI;
        double k = Math.Max(0, 1 - d / (1.5 * Math.PI));
        return Math.Pow(k, 1.5);
    }

    public static byte[] Render(int size, bool priv) {
        int ss = size <= 24 ? 12 : size <= 64 ? 8 : size <= 256 ? 5 : 4;
        double px = 1.0 / size;                            // one pixel, in units
        double thick = Math.Max(0.048, 1.6 * px);         // orbit line width at the head
        double gap = Math.Max(0.016, 0.9 * px);            // dark gap between orbit and core
        double eR = Math.Max(0.041, 1.45 * px);            // electron radius
        double rim = Math.Max(0.012, 0.85 * px);           // core edge highlight width
        double minTail = size <= 32 ? 0.55 : 0.34;         // faintest part of the orbit

        double cosT = Math.Cos(Tilt), sinT = Math.Sin(Tilt);
        double hx = Ra * Math.Cos(Head), hy = Rb * Math.Sin(Head);
        double ex = Cx + hx * cosT - hy * sinT, ey = Cy + hx * sinT + hy * cosT;

        // Palette.
        double[] coreLit  = priv ? new[] { 0.93, 0.95, 0.98 } : new[] { 0.36, 0.40, 0.47 };
        double[] coreDark = priv ? new[] { 0.62, 0.67, 0.75 } : new[] { 0.055, 0.063, 0.082 };
        double[] orbitCol = priv ? new[] { 0.07, 0.08, 0.10 } : new[] { 0.94, 0.96, 1.00 };
        double[] glowCol  = priv ? new[] { 0.20, 0.23, 0.30 } : new[] { 0.80, 0.88, 1.00 };
        double[] edgeCol  = priv ? new[] { 1.00, 1.00, 1.00 } : new[] { 0.86, 0.91, 1.00 };

        byte[] outPx = new byte[size * size * 4];
        for (int py = 0; py < size; py++) {
            for (int pxI = 0; pxI < size; pxI++) {
                double r = 0, g = 0, b = 0, a = 0;
                for (int sy = 0; sy < ss; sy++) {
                    for (int sx = 0; sx < ss; sx++) {
                        double ux = (pxI + (sx + 0.5) / ss) / size;
                        double uy = (py + (sy + 0.5) / ss) / size;
                        C c = Sample(ux, uy, cosT, sinT, ex, ey, thick, gap, eR, rim, minTail, px,
                                     coreLit, coreDark, orbitCol, glowCol, edgeCol, priv);
                        r += c.R; g += c.G; b += c.B; a += c.A;
                    }
                }
                double n = ss * ss;
                r /= n; g /= n; b /= n; a /= n;
                int i = (py * size + pxI) * 4;
                if (a > 0) {
                    outPx[i + 0] = (byte)Math.Round(Clamp01(b / a) * 255);
                    outPx[i + 1] = (byte)Math.Round(Clamp01(g / a) * 255);
                    outPx[i + 2] = (byte)Math.Round(Clamp01(r / a) * 255);
                    outPx[i + 3] = (byte)Math.Round(Clamp01(a) * 255);
                }
            }
        }
        return outPx; // BGRA, straight alpha, top-down
    }

    static C Sample(double ux, double uy, double cosT, double sinT, double ex, double ey,
                    double thick, double gap, double eR, double rim, double minTail, double px,
                    double[] coreLit, double[] coreDark, double[] orbitCol, double[] glowCol, double[] edgeCol, bool priv) {
        C acc = new C();

        // Orbit, in the ellipse's own frame.
        double dx = ux - Cx, dy = uy - Cy;
        double lx = dx * cosT + dy * sinT, ly = -dx * sinT + dy * cosT;
        double t = ClosestAngle(lx, ly);
        double ox = Ra * Math.Cos(t), oy = Rb * Math.Sin(t);
        double dOrbit = Math.Sqrt((lx - ox) * (lx - ox) + (ly - oy) * (ly - oy));
        bool front = Math.Sin(t) > 0;
        double k = Tail(t);
        double width = thick * (0.55 + 0.45 * k);
        double orbitA = minTail + (1 - minTail) * k;
        bool onOrbit = dOrbit <= width / 2;

        // Core.
        double cx = (ux - Cx) / Rs, cy = (uy - Cy) / Rs;
        double rr = Math.Sqrt(cx * cx + cy * cy);
        bool inCore = rr <= 1;

        // Outline that keeps the orbit and electron visible on any background:
        // dark under the light orbit, light under the private variant's dark one.
        double line = Math.Max(0.011, 0.75 * px);
        double[] lineCol = priv ? new[] { 0.96, 0.97, 1.0 } : new[] { 0.04, 0.05, 0.06 };
        double lineA = priv ? 0.45 : 0.42;

        // 1. Back half of the orbit, outside the core.
        if (!front && !inCore) {
            if (dOrbit <= width / 2 + line) acc = Over(Col(lineCol[0], lineCol[1], lineCol[2], lineA * orbitA), acc);
            if (onOrbit) acc = Over(Col(orbitCol[0], orbitCol[1], orbitCol[2], orbitA * 0.9), acc);
        }

        if (inCore) {
            // Lit from the upper left, like the rest of Argon's glass: a flat
            // diagonal gradient rather than a rendered sphere.
            double z = Math.Sqrt(Math.Max(0, 1 - rr * rr));
            double tone = Clamp01(0.5 - 0.5 * (cx * 0.62 + cy * 0.78));
            tone = tone * tone * (3 - 2 * tone);
            C core = Col(Lerp(coreDark[0], coreLit[0], tone), Lerp(coreDark[1], coreLit[1], tone), Lerp(coreDark[2], coreLit[2], tone), 1);
            // Frosted glass: the back of the orbit shows through, softened.
            if (!front) {
                double soft = thick * 3.0;
                double seen = 0.24 * orbitA * Math.Exp(-(dOrbit * dOrbit) / (soft * soft));
                core = Over(Col(glowCol[0], glowCol[1], glowCol[2], seen), core);
            }

            // Fresnel: glass edges catch more light.
            core = Over(Col(edgeCol[0], edgeCol[1], edgeCol[2], Math.Pow(1 - z, 4) * (priv ? 0.15 : 0.18)), core);

            // A crisp highlight along the upper-left edge, a softer one lower right.
            double ang = Math.Atan2(cy, cx);                      // 0 = right, +pi/2 = down
            double band = Smooth(1 - rim / Rs * 2.2, 1 - rim / Rs * 0.6, rr) * (1 - Smooth(1 - rim / Rs * 0.5, 1, rr) * 0.35);
            double up = Math.Max(0, Math.Cos(ang + 2.25));        // up-left
            double dn = Math.Max(0, Math.Cos(ang - 0.85));        // down-right
            core = Over(Col(1, 1, 1, Clamp01(band * (0.55 * Math.Pow(up, 2.2) + 0.20 * Math.Pow(dn, 3)))), core);

            // The private variant's pale core gets a dark rim against light backgrounds.
            if (priv) core = Over(Col(0.10, 0.12, 0.16, 0.40 * Smooth(1 - line / Rs * 1.6, 1, rr)), core);

            // Dark gap where the front of the orbit crosses the core.
            if (front && dOrbit <= width / 2 + gap) {
                core = priv ? Over(Col(1, 1, 1, 0.70), core)
                            : Over(Col(coreDark[0] * 0.6, coreDark[1] * 0.6, coreDark[2] * 0.6, 0.85), core);
            }
            acc = Over(core, acc);
        }

        // 2. Front half of the orbit, over everything.
        if (front) {
            if (!inCore && dOrbit <= width / 2 + line) acc = Over(Col(lineCol[0], lineCol[1], lineCol[2], lineA * orbitA), acc);
            if (onOrbit) acc = Over(Col(orbitCol[0], orbitCol[1], orbitCol[2], orbitA), acc);
        }

        // 3. The electron: a gap around it, a soft glow over the glass, then the dot.
        double de = Math.Sqrt((ux - ex) * (ux - ex) + (uy - ey) * (uy - ey));
        bool small = px > 1.0 / 56;                            // 48 px and below: keep the dot separated
        if (small && de <= eR + gap && de > eR) {
            acc = inCore
                ? Over(priv ? Col(1, 1, 1, 0.75) : Col(coreDark[0] * 0.6, coreDark[1] * 0.6, coreDark[2] * 0.6, 0.85), acc)
                : Over(Col(lineCol[0], lineCol[1], lineCol[2], lineA), acc);
        }
        if (de > eR && inCore && !(small && de <= eR + gap)) {
            double glowR = eR * 2.4;
            acc = Over(Col(glowCol[0], glowCol[1], glowCol[2], (priv ? 0.14 : 0.42) * Math.Exp(-(de * de) / (glowR * glowR))), acc);
        }
        if (de <= eR) {
            double centre = 1 - de / eR;
            acc = priv ? Over(Col(orbitCol[0], orbitCol[1], orbitCol[2], 1), acc)
                       : Over(Col(Lerp(0.88, 1.0, centre), Lerp(0.93, 1.0, centre), 1.0, 1), acc);
        }
        return acc;
    }
}
'@
}

function New-ArgonBitmap([int]$Size, [bool]$Private) {
    $px = [ArgonArt]::Render($Size, $Private)
    $bmp = New-Object System.Drawing.Bitmap($Size, $Size, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
    $rect = New-Object System.Drawing.Rectangle(0, 0, $Size, $Size)
    $data = $bmp.LockBits($rect, [System.Drawing.Imaging.ImageLockMode]::WriteOnly, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
    for ($y = 0; $y -lt $Size; $y++) {
        [System.Runtime.InteropServices.Marshal]::Copy($px, $y * $Size * 4, [IntPtr]($data.Scan0.ToInt64() + $y * $data.Stride), $Size * 4)
    }
    $bmp.UnlockBits($data)
    return $bmp
}

# 32-bit DIB (BITMAPINFOHEADER + BGRA bottom-up + AND mask) for one icon image.
function Get-DibBytes([System.Drawing.Bitmap]$bmp) {
    $s = $bmp.Width
    $ms = New-Object System.IO.MemoryStream
    $bw = New-Object System.IO.BinaryWriter($ms)
    $bw.Write([int]40); $bw.Write([int]$s); $bw.Write([int]($s * 2))
    $bw.Write([int16]1); $bw.Write([int16]32); $bw.Write([int]0)
    $bw.Write([int]($s * $s * 4)); $bw.Write([int]0); $bw.Write([int]0); $bw.Write([int]0); $bw.Write([int]0)
    $rect = New-Object System.Drawing.Rectangle(0, 0, $s, $s)
    $data = $bmp.LockBits($rect, [System.Drawing.Imaging.ImageLockMode]::ReadOnly, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
    $row = New-Object byte[] ($s * 4)
    for ($y = $s - 1; $y -ge 0; $y--) {
        [System.Runtime.InteropServices.Marshal]::Copy([IntPtr]($data.Scan0.ToInt64() + $y * $data.Stride), $row, 0, $s * 4)
        $bw.Write($row)
    }
    $bmp.UnlockBits($data)
    $maskStride = [int]([Math]::Ceiling($s / 32.0) * 4)
    $bw.Write((New-Object byte[] ($maskStride * $s)))  # all zero: alpha channel decides
    $bw.Flush()
    return $ms.ToArray()
}

function Get-PngBytes([System.Drawing.Bitmap]$bmp) {
    $ms = New-Object System.IO.MemoryStream
    $bmp.Save($ms, [System.Drawing.Imaging.ImageFormat]::Png)
    return $ms.ToArray()
}

function Write-Ico([string]$Path, [bool]$Private) {
    $images = @()
    foreach ($s in 16, 20, 24, 32, 40, 48, 64, 96, 128, 256) {
        $bmp = New-ArgonBitmap $s $Private
        $bytes = if ($s -ge 96) { Get-PngBytes $bmp } else { Get-DibBytes $bmp }
        $images += , @($s, $bytes)
        $bmp.Dispose()
    }
    $out = New-Object System.IO.MemoryStream
    $w = New-Object System.IO.BinaryWriter($out)
    $w.Write([int16]0); $w.Write([int16]1); $w.Write([int16]$images.Count)
    $offset = 6 + 16 * $images.Count
    foreach ($img in $images) {
        $s = $img[0]; $len = $img[1].Length
        $dim = if ($s -ge 256) { 0 } else { $s }
        $w.Write([byte]$dim); $w.Write([byte]$dim); $w.Write([byte]0); $w.Write([byte]0)
        $w.Write([int16]1); $w.Write([int16]32); $w.Write([int]$len); $w.Write([int]$offset)
        $offset += $len
    }
    foreach ($img in $images) { $w.Write([byte[]]$img[1]) }
    $w.Flush()
    [System.IO.File]::WriteAllBytes($Path, $out.ToArray())
}

New-Item -ItemType Directory -Force $OutDir | Out-Null
Write-Ico (Join-Path $OutDir 'argon.ico') $false
Write-Ico (Join-Path $OutDir 'argon-private.ico') $true
foreach ($s in 16, 32, 48, 64, 128, 192, 256, 384) {
    $bmp = New-ArgonBitmap $s $false
    $bmp.Save((Join-Path $OutDir "argon-$s.png"), [System.Drawing.Imaging.ImageFormat]::Png)
    $bmp.Dispose()
}
foreach ($s in 192, 384) {
    $bmp = New-ArgonBitmap $s $true
    $bmp.Save((Join-Path $OutDir "argon-private-$s.png"), [System.Drawing.Imaging.ImageFormat]::Png)
    $bmp.Dispose()
}
