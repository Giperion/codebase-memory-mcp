using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Threading.Tasks;
using System.Windows;
using Microsoft.VisualStudio;
using Microsoft.VisualStudio.Shell;
using Microsoft.VisualStudio.Shell.Interop;
using Microsoft.VisualStudio.Text;
using Microsoft.VisualStudio.Text.Editor;
using Task = System.Threading.Tasks.Task;

namespace CodeBase
{
    /// <summary>The commands that open the search windows and go to what was chosen.</summary>
    internal sealed class SearchDialogs
    {
        private const int LongestText = 200;
        private readonly CodeBasePackage package;
        private readonly SearchRecent recent = new SearchRecent();

        public SearchDialogs(CodeBasePackage owner)
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            package = owner;
        }

        public Task FindSymbolAsync() => ShowAsync(new SearchSymbolsWindow(package), useWord: true);

        public async Task OpenFileAsync()
        {
            await package.JoinableTaskFactory.SwitchToMainThreadAsync(package.DisposalToken);
            await ShowAsync(new SearchFilesWindow(package, recent.OpenFiles()), useWord: false);
        }

        public async Task ListMethodsAsync()
        {
            await package.JoinableTaskFactory.SwitchToMainThreadAsync(package.DisposalToken);
            EditorContext editor = EditorContext.Get();
            IWpfTextView view = EditorContext.ActiveView();
            if (editor == null || view == null)
            {
                return;
            }
            FrameworkElement element = PresentationSource.FromVisual(view.VisualElement) != null ? view.VisualElement : Application.Current.MainWindow;
            var window = new SearchMethodsWindow(package, editor, element.PointToScreen(new Point(0, 0)));
            window.Start("");
            window.ShowModal();
            await JumpAsync(window);
        }

        /// <summary>One file is opened at once, among several can be chosen.</summary>
        public async Task OpenCorrespondingFileAsync()
        {
            await package.JoinableTaskFactory.SwitchToMainThreadAsync(package.DisposalToken);
            EditorContext editor = EditorContext.Get();
            if (editor == null)
            {
                return;
            }
            IReadOnlyList<string> files = await SearchCounterpart.FindAsync(package.Workspace, editor.Place.Path, package.DisposalToken);
            await package.JoinableTaskFactory.SwitchToMainThreadAsync(package.DisposalToken);
            if (files.Count > 1)
            {
                await GotoMenu.OpenAtCaretAsync(package, files.Select(Entry).ToArray());
            }
            else if (files.Count == 1)
            {
                await OpenAsync(files[0]);
            }
            else
            {
                package.StatusBar.Show("CodeBase: парного файла нет");
            }
        }

        private GotoEntry Entry(string file) => new GotoEntry(Path.GetFileName(file), Icons.OfFile(file))
        {
            Where = Path.GetFileName(Path.GetDirectoryName(file)),
            Target = new Place(file, 1, 1),
            Run = () => package.JoinableTaskFactory.RunAsync(() => OpenAsync(file)).FileAndForget("codebase/counterpart"),
        };

        /// <summary>Not at the first line but where the caret was, if the file is open.</summary>
        private async Task OpenAsync(string path)
        {
            await package.JoinableTaskFactory.SwitchToMainThreadAsync(package.DisposalToken);
            Guid any = Guid.Empty;
            if (VsShellUtilities.IsDocumentOpen(package, path, any, out _, out _, out IVsWindowFrame frame) && frame != null)
            {
                ErrorHandler.ThrowOnFailure(frame.Show());
                return;
            }
            await package.Navigator.JumpAsync(new Place(path, 1, 1));
        }

        private async Task ShowAsync(SearchWindow window, bool useWord)
        {
            await package.JoinableTaskFactory.SwitchToMainThreadAsync(package.DisposalToken);
            TextOfEditor(out string selected, out string word);
            window.Start(!window.StartsFromEditor ? null : selected ?? (useWord ? word : null));
            window.ShowModal();
            await JumpAsync(window);
        }

        private async Task JumpAsync(SearchWindow window)
        {
            await package.JoinableTaskFactory.SwitchToMainThreadAsync(package.DisposalToken);
            if (window.HasOpened && window.Chosen.Count == 0)
            {
                FocusDocument();
            }
            foreach (Place place in window.Chosen)
            {
                await package.Navigator.JumpAsync(place);
            }
            if (window.WantsReferences && window.Chosen.Count > 0)
            {
                await package.JoinableTaskFactory.SwitchToMainThreadAsync(package.DisposalToken);
                if (await package.GetServiceAsync(typeof(SVsUIShell)) is IVsUIShell shell)
                {
                    Guid group = Ids.Commands;
                    object none = null;
                    shell.PostExecCommand(ref group, Ids.FindReferences, 0, ref none);
                }
            }
        }

        /// <summary>While a window is modal the editor of a file that it opens cannot get the focus.</summary>
        private static void FocusDocument()
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            var selection = Package.GetGlobalService(typeof(SVsShellMonitorSelection)) as IVsMonitorSelection;
            object frame = null;
            selection?.GetCurrentElementValue((uint)VSConstants.VSSELELEMID.SEID_DocumentFrame, out frame);
            (frame as IVsWindowFrame)?.Show();
        }

        /// <summary>What is selected in the editor if it is within one line, and the name at the caret; or null.</summary>
        private static void TextOfEditor(out string selected, out string word)
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            selected = word = null;
            IWpfTextView view = EditorContext.ActiveView();
            if (view == null)
            {
                return;
            }
            string text = view.Selection.SelectedSpans.Count == 1 ? Text(view.Selection.SelectedSpans[0]) : "";
            selected = text.Length > 0 && text.IndexOfAny(new[] { '\r', '\n' }) < 0 ? text : null;
            SnapshotPoint caret = view.Caret.Position.BufferPosition;
            ITextSnapshotLine line = caret.GetContainingLine();
            string code = line.GetText();
            int start = caret - line.Start, end = start;
            while (start > 0 && IsNameLetter(code[start - 1]))
            {
                start--;
            }
            while (end < code.Length && IsNameLetter(code[end]))
            {
                end++;
            }
            word = end > start && end - start <= LongestText ? code.Substring(start, end - start) : null;
        }

        private static string Text(SnapshotSpan span) => span.Length <= LongestText ? span.GetText().Trim() : "";

        private static bool IsNameLetter(char c) => char.IsLetterOrDigit(c) || c == '_';
    }
}
