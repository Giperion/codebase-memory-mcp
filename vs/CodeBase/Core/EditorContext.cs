using System;
using System.Windows.Input;
using Microsoft.VisualStudio;
using Microsoft.VisualStudio.ComponentModelHost;
using Microsoft.VisualStudio.Editor;
using Microsoft.VisualStudio.Shell;
using Microsoft.VisualStudio.Text;
using Microsoft.VisualStudio.Text.Editor;
using Microsoft.VisualStudio.TextManager.Interop;
using Newtonsoft.Json.Linq;

namespace CodeBase
{
    /// <summary>The caret of the active text editor, as the server wants to know it.</summary>
    internal sealed class EditorContext
    {
        private ITextSnapshot unsaved;

        public Place Place { get; private set; }

        /// <summary>Null if no file is open in a text editor. UI thread.</summary>
        public static EditorContext Get()
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            IWpfTextView view = ActiveView();
            if (view == null || !view.TextDataModel.DocumentBuffer.Properties.TryGetProperty(typeof(ITextDocument), out ITextDocument document))
            {
                return null;
            }
            // Down to the buffer of the file: what is seen can be made of several.
            SnapshotPoint? caret = view.BufferGraph.MapDownToBuffer(view.Caret.Position.BufferPosition, PointTrackingMode.Negative,
                                                                    document.TextBuffer, PositionAffinity.Predecessor);
            if (caret == null)
            {
                return null;
            }
            ITextSnapshotLine line = caret.Value.GetContainingLine();
            return new EditorContext
            {
                Place = new Place(document.FilePath, line.LineNumber + 1, caret.Value - line.Start + 1),
                unsaved = document.IsDirty ? caret.Value.Snapshot : null,
            };
        }

        /// <summary>The parameters of editor/goto and the like. Copies the text of an unsaved file: not on the UI
        /// thread.</summary>
        public JObject Question()
        {
            JObject question = FileQuestion();
            question["line"] = Place.Line;
            question["column"] = Place.Column;
            return question;
        }

        public JObject FileQuestion()
        {
            var question = new JObject { ["path"] = Place.Path };
            if (unsaved != null)
            {
                question["text"] = unsaved.GetText();
            }
            return question;
        }

        public static IWpfTextView ActiveView()
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            // The text manager sometimes names a view of the file that is not on the screen.
            if (Keyboard.FocusedElement is IWpfTextView focused && focused.Roles.Contains(PredefinedTextViewRoles.Document))
            {
                return focused;
            }
            var manager = Package.GetGlobalService(typeof(SVsTextManager)) as IVsTextManager;
            if (manager == null || ErrorHandler.Failed(manager.GetActiveView(fMustHaveFocus: 0, pBuffer: null, ppView: out IVsTextView view))
                || view == null)
            {
                return null;
            }
            var components = Package.GetGlobalService(typeof(SComponentModel)) as IComponentModel;
            return components?.GetService<IVsEditorAdaptersFactoryService>().GetWpfTextView(view);
        }
    }
}
