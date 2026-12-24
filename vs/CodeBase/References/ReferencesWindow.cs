using System;
using System.Runtime.InteropServices;
using System.Windows.Input;
using Microsoft.VisualStudio;
using Microsoft.VisualStudio.Imaging;
using Microsoft.VisualStudio.OLE.Interop;
using Microsoft.VisualStudio.Shell;
using Microsoft.VisualStudio.Shell.Interop;

namespace CodeBase
{
    /// <summary>
    /// The tool window with the places. Edit.GoToNextLocation and Edit.GoToPrevLocation (F8 and Shift+F8, or F4 and
    /// Shift+F4) go through its list, also from the editor: it tells Visual Studio that it has the current list of results,
    /// as "Find in Files" does.
    /// </summary>
    [Guid(Ids.ReferencesWindow)]
    internal sealed class ReferencesWindow : ToolWindowPane, IOleCommandTarget
    {
        private const int WmKeyDown = 0x0100, WmSysKeyDown = 0x0104;
        private readonly ReferencesControl control;

        public ReferencesWindow(object owner) : base(null)
        {
            Caption = "Ссылки CodeBase";
            BitmapImageMoniker = KnownMonikers.GoToReference;
            control = new ReferencesControl((CodeBasePackage)owner);
            Content = control;
        }

        public void Find(ReferencesSearch search)
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            control.Show(search);
            BecomeResultList();
            control.FocusList();
        }

        public void FocusList() => control.FocusList();

        private void BecomeResultList()
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            if (GetService(typeof(SVsTrackSelectionEx)) is IVsTrackSelectionEx selection)
            {
                selection.OnElementValueChange((uint)VSConstants.VSSELELEMID.SEID_ResultList, 0, this);
            }
        }

        /// <summary>Before Visual Studio looks for the key among its commands. F5 is for the list here, not for the debugger, and
        /// Escape in the filter does not lead to the editor yet.</summary>
        protected override bool PreProcessMessage(ref System.Windows.Forms.Message m)
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            if (m.Msg == WmKeyDown || m.Msg == WmSysKeyDown)
            {
                Key key = KeyInterop.KeyFromVirtualKey(m.WParam.ToInt32());
                if ((key == Key.F5 || key == Key.F3 || key == Key.Escape || key == Key.Delete || key == Key.Cancel || key == Key.F || key == Key.C) && control.IsKeyboardFocusWithin
                    && IsOurs(key) && control.HandleKey(key))
                {
                    return true;
                }
            }
            return base.PreProcessMessage(ref m);
        }

        /// <summary>The letters alone are typing, or switches that arrive as usual.</summary>
        private static bool IsOurs(Key key) => (key != Key.F && key != Key.C) || Keyboard.Modifiers == ModifierKeys.Control;

        int IOleCommandTarget.QueryStatus(ref Guid pguidCmdGroup, uint cCmds, OLECMD[] prgCmds, IntPtr pCmdText)
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            if (cCmds == 1 && StepOf(pguidCmdGroup, prgCmds[0].cmdID) != 0)
            {
                prgCmds[0].cmdf = (uint)(OLECMDF.OLECMDF_SUPPORTED | OLECMDF.OLECMDF_ENABLED);
                return VSConstants.S_OK;
            }
            return GetService(typeof(IOleCommandTarget)) is IOleCommandTarget next && next != this
                       ? next.QueryStatus(ref pguidCmdGroup, cCmds, prgCmds, pCmdText)
                       : (int)Microsoft.VisualStudio.OLE.Interop.Constants.OLECMDERR_E_NOTSUPPORTED;
        }

        int IOleCommandTarget.Exec(ref Guid pguidCmdGroup, uint nCmdID, uint nCmdexecopt, IntPtr pvaIn, IntPtr pvaOut)
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            int step = StepOf(pguidCmdGroup, nCmdID);
            if (step != 0)
            {
                control.Move(step);
                return VSConstants.S_OK;
            }
            return GetService(typeof(IOleCommandTarget)) is IOleCommandTarget next && next != this
                       ? next.Exec(ref pguidCmdGroup, nCmdID, nCmdexecopt, pvaIn, pvaOut)
                       : (int)Microsoft.VisualStudio.OLE.Interop.Constants.OLECMDERR_E_NOTSUPPORTED;
        }

        private static int StepOf(Guid group, uint id) =>
            group != VSConstants.GUID_VSStandardCommandSet97              ? 0
            : id == (uint)VSConstants.VSStd97CmdID.NextLocation           ? 1
            : id == (uint)VSConstants.VSStd97CmdID.PreviousLocation       ? -1
                                                                          : 0;
    }
}
