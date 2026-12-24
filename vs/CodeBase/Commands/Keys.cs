using System;
using System.ComponentModel;
using System.Runtime.InteropServices;
using System.Windows.Input;
using Microsoft.VisualStudio;
using Microsoft.VisualStudio.OLE.Interop;
using Microsoft.VisualStudio.Shell;
using Microsoft.VisualStudio.Shell.Interop;
using Microsoft.VisualStudio.Text.Editor;

namespace CodeBase
{
    /// <summary>
    /// Brings the keys of CodeBase.vsct to life. They are not in the scopes "Global" and "Text Editor" but in two of our
    /// own, which Visual Studio itself never looks at, and that has two reasons:
    ///  - A key in a common scope is taken from the start, even if this extension stays away because of the other one with
    ///    the same keys: that one would lose them. Of two equal keys in one scope only one counts, and which is chance.
    ///  - Visual Studio has a command of its own on Shift+Alt+O in "Global", and wins there.
    /// So this class sees the keys of the main thread before Visual Studio does and asks it whether they stand in our
    /// scopes. In the options both scopes can be changed like any other. The settings of the user are not touched.
    /// </summary>
    internal sealed class Keys : IDisposable
    {
        private const int WhGetMessage = 3, HcAction = 0;
        private const uint WmKeyDown = 0x0100, WmSysKeyDown = 0x0104;
        private const int VkShift = 0x10, VkControl = 0x11, VkAlt = 0x12, VkF1 = 0x70, VkF24 = 0x87;

        /// <summary>A key that no keyboard has. It takes the place of the one that was used: if Windows saw Alt go down and
        /// up with nothing in between, the menu would open.</summary>
        private const int VkNothing = 0xE8;

        private readonly CodeBasePackage package;
        private readonly IVsFilterKeys2 table;
        private readonly IVsUIShell shell;
        private readonly HookProc hookProc; // kept: Windows has only a pointer
        private readonly Guid[] everywhere = { Ids.GlobalKeys };
        private readonly Guid[] inEditor = { Ids.EditorKeys, Ids.GlobalKeys };
        private readonly MSG[] key = new MSG[1];
        private IntPtr hook;

        public Keys(CodeBasePackage owner, IVsFilterKeys2 filter, IVsUIShell uiShell)
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            package = owner;
            table = filter;
            shell = uiShell;
            hookProc = OnMessage;
            hook = SetWindowsHookEx(WhGetMessage, hookProc, IntPtr.Zero, GetCurrentThreadId());
            if (hook == IntPtr.Zero)
            {
                Log.Write("Клавиши не работают: " + new Win32Exception().Message);
            }
        }

        private delegate IntPtr HookProc(int code, IntPtr removed, IntPtr message);

        public void Dispose()
        {
            if (hook != IntPtr.Zero)
            {
                UnhookWindowsHookEx(hook);
                hook = IntPtr.Zero;
            }
        }

        /// <summary>Called for each message of the main thread, so what is no key has to leave at once.</summary>
        private IntPtr OnMessage(int code, IntPtr removed, IntPtr message)
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            if (code == HcAction && removed != IntPtr.Zero)
            {
                uint number = (uint)Marshal.ReadInt32(message, IntPtr.Size); // MSG.message
                if ((number == WmKeyDown || number == WmSysKeyDown) && package.IsActive)
                {
                    try
                    {
                        Take(message);
                    }
                    catch (Exception e)
                    {
                        Log.Write("Клавиша не обработана", e); // must not get into Windows
                    }
                }
            }
            return CallNextHookEx(IntPtr.Zero, code, removed, message);
        }

        private void Take(IntPtr message)
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            key[0] = Marshal.PtrToStructure<MSG>(message);
            int code = key[0].wParam.ToInt32();
            // Letters without Ctrl and Alt are typing.
            if (code == VkShift || code == VkControl || code == VkAlt
                || (!IsDown(VkAlt) && !IsDown(VkControl) && (code < VkF1 || code > VkF24)))
            {
                return;
            }
            bool editor = Keyboard.FocusedElement is IWpfTextView view && view.Roles.Contains(PredefinedTextViewRoles.Document);
            Guid[] scopes = editor ? inEditor : everywhere;
            if (!Find(__VSTRANSACCELEXFLAGS.VSTAEXF_IgnoreActiveKBScopes, scopes, out Guid group, out uint id) || group != Ids.Commands
                || (!editor && HasWindowOwnKey()))
            {
                return;
            }
            object none = null;
            if (ErrorHandler.Succeeded(shell.PostExecCommand(ref group, id, 0, ref none)))
            {
                Marshal.WriteIntPtr(message, 2 * IntPtr.Size, new IntPtr(VkNothing)); // MSG.wParam
            }
        }

        /// <summary>A designer, say the editor of dialogs, may have the key in its own scope, which comes before "Global".</summary>
        private bool HasWindowOwnKey()
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            var none = new Guid[0];
            return Find(0, none, out Guid group, out uint id)
                   && !(Find(__VSTRANSACCELEXFLAGS.VSTAEXF_IgnoreActiveKBScopes | __VSTRANSACCELEXFLAGS.VSTAEXF_UseGlobalKBScope, none,
                             out Guid globalGroup, out uint globalId)
                        && group == globalGroup && id == globalId);
        }

        /// <summary>Which command does the key mean? Without VSTAEXF_AllowModalState there is none while a dialog is
        /// open.</summary>
        private bool Find(__VSTRANSACCELEXFLAGS where, Guid[] scopes, out Guid group, out uint id)
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            return ErrorHandler.Succeeded(table.TranslateAcceleratorEx(key, (uint)(where | __VSTRANSACCELEXFLAGS.VSTAEXF_NoFireCommand),
                                                                       (uint)scopes.Length, scopes, out group, out id,
                                                                       out int translated, out _))
                   && translated != 0;
        }

        private static bool IsDown(int code) => GetKeyState(code) < 0;

        [DllImport("user32.dll", SetLastError = true)]
        private static extern IntPtr SetWindowsHookEx(int kind, HookProc proc, IntPtr module, uint thread);

        [DllImport("user32.dll")]
        private static extern bool UnhookWindowsHookEx(IntPtr hook);

        [DllImport("user32.dll")]
        private static extern IntPtr CallNextHookEx(IntPtr hook, int code, IntPtr removed, IntPtr message);

        [DllImport("user32.dll")]
        private static extern short GetKeyState(int code);

        [DllImport("kernel32.dll")]
        private static extern uint GetCurrentThreadId();
    }
}
