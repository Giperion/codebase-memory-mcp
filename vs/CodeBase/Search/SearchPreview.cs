using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Threading;
using System.Threading.Tasks;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Documents;
using System.Windows.Media;
using Microsoft.VisualStudio.ComponentModelHost;
using Microsoft.VisualStudio.PlatformUI;
using Microsoft.VisualStudio.Shell;
using Microsoft.VisualStudio.Text.Classification;
using Task = System.Threading.Tasks.Task;

namespace CodeBase
{
    /// <summary>The lines of the source around the selected row, in the font and the colours of the editor.</summary>
    internal sealed class SearchPreview : Border
    {
        private const int LinesBefore = 2, LinesAfter = 4, LongestLine = 400;
        private readonly TextBlock[] lines = new TextBlock[LinesBefore + 1 + LinesAfter];
        private CancellationTokenSource reading = new CancellationTokenSource();
        private SearchItem shown;

        public SearchPreview()
        {
            BorderThickness = new Thickness(1);
            Padding = new Thickness(4, 2, 4, 2);
            SetResourceReference(BorderBrushProperty, EnvironmentColors.ToolWindowBorderBrushKey);
            var panel = new StackPanel();
            for (int i = 0; i < lines.Length; i++)
            {
                lines[i] = new TextBlock { Text = " ", TextTrimming = TextTrimming.CharacterEllipsis };
                panel.Children.Add(lines[i]);
            }
            lines[LinesBefore].SetResourceReference(TextBlock.BackgroundProperty, TreeViewColors.SelectedItemInactiveBrushKey);
            Child = panel;
            Loaded += (s, e) =>
            {
                ThreadHelper.ThrowIfNotOnUIThread();
                UseEditorColors();
            };
            Unloaded += (s, e) => reading.Cancel();
            IsVisibleChanged += (s, e) => Show(shown);
        }

        /// <summary>Null: nothing is selected.</summary>
        public void Show(SearchItem item)
        {
            shown = item;
            reading.Cancel();
            if (IsVisible)
            {
                reading = new CancellationTokenSource();
                ShowAsync(item, reading.Token).FileAndForget("codebase/preview");
            }
        }

        private async Task ShowAsync(SearchItem item, CancellationToken cancel)
        {
            try
            {
                string[] text = item == null ? new string[0] : await Task.Run(() => Read(item.Target, cancel), cancel);
                await ThreadHelper.JoinableTaskFactory.SwitchToMainThreadAsync(cancel);
                for (int i = 0; i < lines.Length; i++)
                {
                    string line = i < text.Length ? text[i] : "";
                    int at = i == LinesBefore && item != null ? line.IndexOf(item.Name, StringComparison.Ordinal) : -1;
                    lines[i].Inlines.Clear();
                    if (at >= 0)
                    {
                        lines[i].Inlines.Add(line.Substring(0, at));
                        lines[i].Inlines.Add(new Bold(new Run(item.Name)));
                        line = line.Substring(at + item.Name.Length);
                    }
                    lines[i].Inlines.Add(line.Length > 0 || at >= 0 ? line : " "); // keeps its height
                }
            }
            catch (OperationCanceledException)
            {
            }
        }

        /// <summary>One text for each line, without the blanks that all have in common.</summary>
        private static string[] Read(Place place, CancellationToken cancel)
        {
            var text = new List<string>();
            try
            {
                int number = 0, first = place.Line - LinesBefore;
                for (; first + text.Count < 1;)
                {
                    text.Add("");
                }
                foreach (string line in File.ReadLines(place.Path))
                {
                    number++;
                    if (number % 1000 == 0)
                    {
                        cancel.ThrowIfCancellationRequested();
                    }
                    if (number > place.Line + LinesAfter)
                    {
                        break;
                    }
                    if (number >= first)
                    {
                        string plain = line.Replace("\t", "    ").TrimEnd();
                        text.Add(plain.Length > LongestLine ? plain.Substring(0, LongestLine) : plain);
                    }
                }
            }
            catch (Exception e) when (e is IOException || e is UnauthorizedAccessException)
            {
                return new[] { "", "", e.Message };
            }
            int indent = text.Where(line => line.Trim().Length > 0).Select(line => line.Length - line.TrimStart().Length)
                             .DefaultIfEmpty(0).Min();
            return text.Select(line => line.Length >= indent ? line.Substring(indent) : "").ToArray();
        }

        private void UseEditorColors()
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            var components = Package.GetGlobalService(typeof(SComponentModel)) as IComponentModel;
            var text = components?.GetService<IClassificationFormatMapService>().GetClassificationFormatMap("text").DefaultTextProperties;
            if (text == null)
            {
                return;
            }
            TextElement.SetFontFamily(this, text.Typeface.FontFamily);
            TextElement.SetForeground(this, text.ForegroundBrush);
            ResourceDictionary view = components.GetService<IEditorFormatMapService>().GetEditorFormatMap("text").GetProperties("TextView Background");
            Background = view[EditorFormatDefinition.BackgroundBrushId] as Brush ?? Background;
        }
    }
}
