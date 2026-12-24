using System;
using System.Collections.Generic;
using System.IO;
using System.Threading.Tasks;
using Microsoft.VisualStudio;
using Microsoft.VisualStudio.Shell;
using Microsoft.VisualStudio.Shell.Interop;
using Microsoft.VisualStudio.TextManager.Interop;

namespace CodeBase
{
    /// <summary>
    /// Opens files at a place and remembers where a jump started and where it went, for NavigateBack and NavigateForward.
    /// Unlike the history of Visual Studio this one only has jumps, not every place where the caret was put.
    /// </summary>
    internal sealed class Navigator
    {
        private const int MostPlaces = 100;
        private readonly AsyncPackage package;
        private readonly List<Place> places = new List<Place>();
        private int current = -1;

        public Navigator(AsyncPackage owner)
        {
            package = owner;
        }

        /// <summary>Any thread. An exception says why it could not be opened.</summary>
        public async Task JumpAsync(Place target)
        {
            if (!await Task.Run(() => File.Exists(target.Path)))
            {
                throw new FileNotFoundException("Нет файла " + target.Path);
            }
            await package.JoinableTaskFactory.SwitchToMainThreadAsync(package.DisposalToken);
            Place origin = EditorContext.Get()?.Place;
            Show(target);
            if (current + 1 < places.Count)
            {
                places.RemoveRange(current + 1, places.Count - current - 1);
            }
            Add(origin);
            Add(target);
            current = places.Count - 1;
        }

        /// <summary>One jump back (-1) or forward (1). False if there is none.</summary>
        public bool Move(int step)
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            int next = current + step;
            if (next < 0 || next >= places.Count)
            {
                return false;
            }
            // Coming back later should lead to where work went on, not to where the jump ended.
            Place here = EditorContext.Get()?.Place;
            if (here != null && current >= 0 && string.Equals(here.Path, places[current].Path, StringComparison.OrdinalIgnoreCase))
            {
                places[current] = here;
            }
            current = next;
            Show(places[next]);
            return true;
        }

        private void Add(Place place)
        {
            if (place == null || (places.Count > 0 && places[places.Count - 1].SameLine(place)))
            {
                return;
            }
            places.Add(place);
            if (places.Count > MostPlaces)
            {
                places.RemoveAt(0);
            }
        }

        private void Show(Place place)
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            VsShellUtilities.OpenDocument(package, place.Path, VSConstants.LOGVIEWID.TextView_guid, out _, out _,
                                          out IVsWindowFrame frame, out IVsTextView view);
            if (view == null)
            {
                frame?.Show(); // not a text, or another editor
                return;
            }
            ErrorHandler.ThrowOnFailure(frame.Show());
            int line = Math.Max(0, place.Line - 1);
            int column = Math.Max(0, place.Column - 1);
            if (ErrorHandler.Succeeded(view.GetBuffer(out IVsTextLines buffer)) && buffer != null)
            {
                buffer.GetLineCount(out int lines);
                line = Math.Min(line, Math.Max(0, lines - 1));
                buffer.GetLengthOfLine(line, out int length);
                column = Math.Min(column, length);
                // Over the text manager, because then Visual Studio's own "navigate backward" knows the jump, too.
                var manager = Package.GetGlobalService(typeof(SVsTextManager)) as IVsTextManager;
                Guid text = VSConstants.LOGVIEWID.TextView_guid;
                manager?.NavigateToLineAndColumn(buffer, ref text, line, column, line, column);
            }
            view.CenterLines(line, 1);
            view.SendExplicitFocus();
        }
    }
}
