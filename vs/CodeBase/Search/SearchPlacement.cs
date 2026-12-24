using System;
using System.Linq;
using System.Runtime.InteropServices;
using System.Windows;
using System.Windows.Interop;

namespace CodeBase
{
    /// <summary>
    /// Size and place of a window as text, in pixels of the screen: units of WPF mean something else on each monitor.
    /// </summary>
    internal static class SearchPlacement
    {
        private const uint MonitorNearest = 2, NoSize = 1, NoZOrder = 4, NoActivate = 0x10;

        public static string Of(Window window)
        {
            IntPtr handle = new WindowInteropHelper(window).Handle;
            if (window.WindowState != WindowState.Normal)
            {
                return ""; // maximized: the next one starts with the size it is made with
            }
            return handle != IntPtr.Zero && GetWindowRect(handle, out Rectangle r)
                       ? $"{r.Left};{r.Top};{r.Right - r.Left};{r.Bottom - r.Top}"
                       : "";
        }

        /// <summary>The size already before Windows makes the window: to change it afterwards costs WPF a tenth of a
        /// second.</summary>
        public static void PrepareSize(Window window, string remembered)
        {
            if (TryRead(remembered, out int[] n))
            {
                double scale = ScaleAt(n[0] + n[2] / 2, n[1] + n[3] / 2);
                window.Width = n[2] / scale;
                window.Height = n[3] / scale;
            }
        }

        public static void Restore(Window window, string remembered)
        {
            if (TryRead(remembered, out int[] n))
            {
                window.WindowStartupLocation = WindowStartupLocation.Manual;
                Move(window, n[0], n[1], n[2], n[3]);
            }
        }

        /// <summary>At a point of the screen, with the remembered size or that of the window.</summary>
        public static void RestoreSize(Window window, string remembered, Point at)
        {
            window.WindowStartupLocation = WindowStartupLocation.Manual;
            double scale = ScaleAt((int)at.X, (int)at.Y);
            bool known = TryRead(remembered, out int[] n);
            Move(window, (int)at.X, (int)at.Y, known ? n[2] : (int)(window.Width * scale), known ? n[3] : (int)(window.Height * scale));
        }

        private static double ScaleAt(int x, int y)
        {
            IntPtr monitor = MonitorFromPoint(new ScreenPoint { X = x, Y = y }, MonitorNearest);
            return GetDpiForMonitor(monitor, 0, out uint dpi, out _) == 0 ? dpi / 96.0 : 1;
        }

        private static bool TryRead(string remembered, out int[] numbers)
        {
            numbers = remembered.Split(';').Select(part => int.TryParse(part, out int number) ? number : int.MinValue).ToArray();
            return numbers.Length == 4 && !numbers.Contains(int.MinValue) && numbers[2] > 0 && numbers[3] > 0;
        }

        /// <summary>Never outside of the screens that are there now.</summary>
        private static void Move(Window window, int left, int top, int width, int height)
        {
            IntPtr monitor = MonitorFromPoint(new ScreenPoint { X = left + width / 2, Y = top + height / 2 }, MonitorNearest);
            var info = new MonitorInfo { Size = Marshal.SizeOf(typeof(MonitorInfo)) };
            if (GetMonitorInfo(monitor, ref info))
            {
                Rectangle work = info.Work;
                width = Math.Min(width, work.Right - work.Left);
                height = Math.Min(height, work.Bottom - work.Top);
                left = Math.Max(work.Left, Math.Min(left, work.Right - width));
                top = Math.Max(work.Top, Math.Min(top, work.Bottom - height));
            }
            IntPtr handle = new WindowInteropHelper(window).Handle;
            SetWindowPos(handle, IntPtr.Zero, left, top, 0, 0, NoSize | NoZOrder | NoActivate);
            // On the way to a monitor with another resolution Windows scales the size.
            if (GetWindowRect(handle, out Rectangle now)
                && (Math.Abs(now.Right - now.Left - width) > 1 || Math.Abs(now.Bottom - now.Top - height) > 1))
            {
                SetWindowPos(handle, IntPtr.Zero, left, top, width, height, NoZOrder | NoActivate);
            }
        }

        [StructLayout(LayoutKind.Sequential)]
        private struct Rectangle
        {
            public int Left, Top, Right, Bottom;
        }

        [StructLayout(LayoutKind.Sequential)]
        private struct ScreenPoint
        {
            public int X, Y;
        }

        [StructLayout(LayoutKind.Sequential)]
        private struct MonitorInfo
        {
            public int Size;
            public Rectangle Monitor, Work;
            public uint Flags;
        }

        [DllImport("user32.dll")]
        private static extern bool GetWindowRect(IntPtr window, out Rectangle rectangle);

        [DllImport("user32.dll")]
        private static extern bool SetWindowPos(IntPtr window, IntPtr after, int x, int y, int width, int height, uint flags);

        [DllImport("user32.dll")]
        private static extern IntPtr MonitorFromPoint(ScreenPoint point, uint flags);

        [DllImport("user32.dll")]
        private static extern bool GetMonitorInfo(IntPtr monitor, ref MonitorInfo info);

        [DllImport("shcore.dll")]
        private static extern int GetDpiForMonitor(IntPtr monitor, int kind, out uint x, out uint y);
    }
}
