using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using Microsoft.VisualStudio;
using Microsoft.VisualStudio.Shell;
using Microsoft.VisualStudio.Shell.Interop;

namespace CodeBase
{
    /// <summary>The open files in the order in which they were used, for the top of the list of files.</summary>
    internal sealed class SearchRecent : IVsWindowFrameEvents
    {
        private readonly List<string> used = new List<string>(); // the last one at the end

        public SearchRecent()
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            (Package.GetGlobalService(typeof(SVsUIShell)) as IVsUIShell7)?.AdviseWindowFrameEvents(this);
        }

        /// <summary>
        /// The file used before this one first, the current one last: who opens the list wants to go somewhere else. UI thread.
        /// </summary>
        public IReadOnlyList<string> OpenFiles()
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            var open = new List<string>();
            var shell = Package.GetGlobalService(typeof(SVsUIShell)) as IVsUIShell;
            if (shell != null && ErrorHandler.Succeeded(shell.GetDocumentWindowEnum(out IEnumWindowFrames all)) && all != null)
            {
                var one = new IVsWindowFrame[1];
                while (all.Next(1, one, out uint fetched) == VSConstants.S_OK && fetched == 1)
                {
                    string path = PathOf(one[0]);
                    if (path != null && !open.Contains(path, StringComparer.OrdinalIgnoreCase))
                    {
                        open.Add(path);
                    }
                }
            }
            var files = open.OrderByDescending(path => used.FindIndex(u => Same(u, path))).ToList();
            if (files.Count > 1 && used.Count > 0 && Same(files[0], used[used.Count - 1]))
            {
                files.Add(files[0]);
                files.RemoveAt(0);
            }
            return files;
        }

        void IVsWindowFrameEvents.OnActiveFrameChanged(IVsWindowFrame oldFrame, IVsWindowFrame newFrame)
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            string path = PathOf(newFrame);
            if (path != null)
            {
                used.RemoveAll(u => Same(u, path));
                used.Add(path);
            }
        }

        void IVsWindowFrameEvents.OnFrameDestroyed(IVsWindowFrame frame)
        {
        }

        void IVsWindowFrameEvents.OnFrameCreated(IVsWindowFrame frame)
        {
        }

        void IVsWindowFrameEvents.OnFrameIsVisibleChanged(IVsWindowFrame frame, bool newIsVisible)
        {
        }

        void IVsWindowFrameEvents.OnFrameIsOnScreenChanged(IVsWindowFrame frame, bool newIsOnScreen)
        {
        }

        private static bool Same(string a, string b) => string.Equals(a, b, StringComparison.OrdinalIgnoreCase);

        /// <summary>Null for tool windows and what is no file.</summary>
        private static string PathOf(IVsWindowFrame frame)
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            if (frame == null || ErrorHandler.Failed(frame.GetProperty((int)__VSFPROPID.VSFPROPID_pszMkDocument, out object moniker))
                || !(moniker is string path) || path.IndexOfAny(Path.GetInvalidPathChars()) >= 0 || !Path.IsPathRooted(path)
                || path.EndsWith("\\"))
            {
                return null;
            }
            return path;
        }
    }
}
