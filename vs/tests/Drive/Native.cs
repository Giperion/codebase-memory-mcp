using System;
using System.Runtime.InteropServices;
using System.Runtime.InteropServices.ComTypes;
using System.Text;

namespace CodeBase.Tests
{
    internal static class Native
    {
        public const uint AllAccess = 0x10000000; // GENERIC_ALL
        public const uint WmClose = 0x0010, WmKeyDown = 0x0100, WmKeyUp = 0x0101, WmChar = 0x0102, WmSysKeyDown = 0x0104, WmSysKeyUp = 0x0105,
                          ButtonClick = 0x00F5, WmMouseMove = 0x0200, WmLeftDown = 0x0201, WmLeftUp = 0x0202;

        public delegate bool WindowProc(IntPtr window, IntPtr parameter);

        [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
        public struct StartupInfo
        {
            public int Size;
            public string Reserved, Desktop, Title;
            public int X, Y, Width, Height, CharsX, CharsY, Fill, Flags;
            public short ShowWindow, Reserved2;
            public IntPtr Reserved3, Input, Output, Error;
        }

        [StructLayout(LayoutKind.Sequential)]
        public struct ProcessInformation
        {
            public IntPtr Process, Thread;
            public int ProcessId, ThreadId;
        }

        [StructLayout(LayoutKind.Sequential)]
        public struct Rect
        {
            public int Left, Top, Right, Bottom;
        }

        [StructLayout(LayoutKind.Sequential)]
        public struct Point
        {
            public int X, Y;
        }

        [DllImport("user32.dll")]
        public static extern IntPtr RealChildWindowFromPoint(IntPtr parent, Point point);

        [DllImport("user32.dll")]
        public static extern int MapWindowPoints(IntPtr from, IntPtr to, ref Point point, int count);

        [DllImport("user32.dll")]
        public static extern bool ScreenToClient(IntPtr window, ref Point point);

        [DllImport("user32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        public static extern IntPtr CreateDesktop(string name, IntPtr device, IntPtr mode, int flags, uint access, IntPtr security);

        [DllImport("user32.dll", SetLastError = true)]
        public static extern bool EnumDesktopWindows(IntPtr desktop, WindowProc proc, IntPtr parameter);

        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        public static extern bool CreateProcess(string application, StringBuilder commandLine, IntPtr processSecurity, IntPtr threadSecurity,
                                                bool inherit, uint flags, IntPtr environment, string folder, ref StartupInfo startup,
                                                out ProcessInformation information);

        [DllImport("kernel32.dll")]
        public static extern IntPtr GetStdHandle(int which);

        [DllImport("kernel32.dll")]
        public static extern bool CloseHandle(IntPtr handle);

        [DllImport("user32.dll")]
        public static extern int GetWindowThreadProcessId(IntPtr window, out int process);

        [DllImport("user32.dll")]
        public static extern bool IsWindowVisible(IntPtr window);

        [DllImport("user32.dll")]
        public static extern bool GetWindowRect(IntPtr window, out Rect rect);

        [DllImport("user32.dll", CharSet = CharSet.Unicode)]
        public static extern int GetWindowText(IntPtr window, StringBuilder text, int size);

        [DllImport("user32.dll", CharSet = CharSet.Unicode)]
        public static extern int GetClassName(IntPtr window, StringBuilder text, int size);

        [DllImport("user32.dll")]
        public static extern bool PrintWindow(IntPtr window, IntPtr context, uint flags);

        [DllImport("user32.dll")]
        public static extern bool SetProcessDpiAwarenessContext(IntPtr context);

        [DllImport("kernel32.dll")]
        public static extern int GetCurrentThreadId();

        [DllImport("user32.dll", SetLastError = true)]
        public static extern bool AttachThreadInput(int from, int to, bool attach);

        [DllImport("user32.dll")]
        public static extern bool GetKeyboardState(byte[] state);

        [DllImport("user32.dll")]
        public static extern bool SetKeyboardState(byte[] state);

        [DllImport("user32.dll")]
        public static extern IntPtr GetDlgItem(IntPtr window, int id);

        [DllImport("user32.dll")]
        public static extern bool SetWindowPos(IntPtr window, IntPtr after, int x, int y, int width, int height, uint flags);

        [DllImport("user32.dll")]
        public static extern IntPtr GetFocus();

        [DllImport("user32.dll")]
        public static extern IntPtr SetFocus(IntPtr window);

        [DllImport("user32.dll")]
        public static extern IntPtr SetActiveWindow(IntPtr window);

        [DllImport("user32.dll")]
        public static extern bool PostMessage(IntPtr window, uint message, IntPtr w, IntPtr l);

        [DllImport("user32.dll")]
        public static extern uint MapVirtualKey(uint code, uint kind);

        [DllImport("ole32.dll")]
        public static extern int GetRunningObjectTable(int reserved, out IRunningObjectTable table);

        [DllImport("ole32.dll")]
        public static extern int CreateBindCtx(int reserved, out IBindCtx context);

        [DllImport("ole32.dll")]
        public static extern int CoRegisterMessageFilter(IMessageFilter filter, out IMessageFilter old);
    }

    /// <summary>A busy Visual Studio rejects calls: ask again instead of failing.</summary>
    [ComImport, Guid("00000016-0000-0000-C000-000000000046"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    internal interface IMessageFilter
    {
        [PreserveSig] int HandleInComingCall(int type, IntPtr caller, int ticks, IntPtr info);
        [PreserveSig] int RetryRejectedCall(IntPtr callee, int ticks, int reject);
        [PreserveSig] int MessagePending(IntPtr callee, int ticks, int type);
    }

    internal sealed class RetryFilter : IMessageFilter
    {
        private const int LongestMs = 60000;

        public int HandleInComingCall(int type, IntPtr caller, int ticks, IntPtr info) => 0;
        public int RetryRejectedCall(IntPtr callee, int ticks, int reject) => ticks < LongestMs ? 200 : -1;
        public int MessagePending(IntPtr callee, int ticks, int type) => 2;
    }
}
