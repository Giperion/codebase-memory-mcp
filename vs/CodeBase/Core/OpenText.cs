using System;
using System.IO;
using System.Linq;
using System.Runtime.InteropServices;
using System.Threading.Tasks;
using Microsoft.VisualStudio;
using Microsoft.VisualStudio.ComponentModelHost;
using Microsoft.VisualStudio.Editor;
using Microsoft.VisualStudio.Shell;
using Microsoft.VisualStudio.Shell.Interop;
using Microsoft.VisualStudio.Text;
using Microsoft.VisualStudio.TextManager.Interop;
using Microsoft.VisualStudio.Threading;

namespace CodeBase
{
    /// <summary>Files as they are in the editor now. The server knows them as they were saved, so its lines can be old.</summary>
    internal static class OpenText
    {
        /// <summary>The text of an open file, null if it is not open. Loads nothing. UI thread.</summary>
        public static ITextSnapshot Find(string path, out bool unsaved)
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            unsaved = false;
            var table = Package.GetGlobalService(typeof(SVsRunningDocumentTable));
            if (!(table is IVsRunningDocumentTable4 files) || !files.IsMonikerValid(path))
            {
                return null;
            }
            uint cookie = files.GetDocumentCookie(path);
            if ((files.GetDocumentFlags(cookie) & (uint)_VSRDTFLAGS4.RDT_PendingInitialization) != 0)
            {
                return null; // a tab of the last session that nobody has looked at
            }
            object data;
            try
            {
                data = files.GetDocumentData(cookie);
            }
            catch (COMException)
            {
                return null;
            }
            var lines = data as IVsTextBuffer;
            if (lines == null && data is IVsTextBufferProvider provider && ErrorHandler.Succeeded(provider.GetTextBuffer(out IVsTextLines provided)))
            {
                lines = provided;
            }
            var components = Package.GetGlobalService(typeof(SComponentModel)) as IComponentModel;
            ITextBuffer buffer = lines == null ? null : components?.GetService<IVsEditorAdaptersFactoryService>().GetDocumentBuffer(lines);
            if (buffer == null)
            {
                return null;
            }
            unsaved = buffer.Properties.TryGetProperty(typeof(ITextDocument), out ITextDocument document) && document.IsDirty;
            return buffer.CurrentSnapshot;
        }

        /// <summary>
        /// Where a line is now that stood at `place` when the server read the file: the nearest one with the same text.
        /// The place itself if there is none. `code`: the line without the blanks around it. Any thread.
        /// </summary>
        public static async Task<Place> FindAgainAsync(AsyncPackage package, Place place, string code)
        {
            if (string.IsNullOrEmpty(code))
            {
                return place;
            }
            await package.JoinableTaskFactory.SwitchToMainThreadAsync(package.DisposalToken);
            ITextSnapshot open = Find(place.Path, out _);
            await TaskScheduler.Default;
            int line;
            if (open != null)
            {
                line = Nearest(open.LineCount, place.Line - 1, i => IsSame(open.GetLineFromLineNumber(i).GetText(), code));
            }
            else
            {
                string[] lines;
                try
                {
                    lines = File.ReadAllLines(place.Path);
                }
                catch (Exception e) when (e is IOException || e is UnauthorizedAccessException)
                {
                    return place;
                }
                line = Nearest(lines.Length, place.Line - 1, i => IsSame(lines[i], code));
            }
            return line < 0 || line == place.Line - 1 ? place : new Place(place.Path, line + 1, place.Column);
        }

        /// <summary>The server cuts long lines.</summary>
        private static bool IsSame(string line, string code) => line.Trim() == code || (code.Length > 80 && line.Trim().StartsWith(code, StringComparison.Ordinal));

        private static int Nearest(int count, int from, Func<int, bool> fits)
        {
            for (int distance = 0; distance < Math.Max(count, from + 1); distance++)
            {
                foreach (int i in new[] { from - distance, from + distance }.Distinct())
                {
                    if (i >= 0 && i < count && fits(i))
                    {
                        return i;
                    }
                }
            }
            return -1;
        }
    }
}
