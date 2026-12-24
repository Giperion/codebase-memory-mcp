using System;
using System.Collections.Generic;
using System.Collections.ObjectModel;
using System.Linq;
using System.Runtime.InteropServices;
using System.Threading;
using System.Threading.Tasks;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Controls.Primitives;
using System.Windows.Input;
using System.Windows.Interop;
using System.Windows.Media;
using System.Windows.Threading;
using Microsoft.VisualStudio.Imaging.Interop;
using Microsoft.VisualStudio.OLE.Interop;
using Microsoft.VisualStudio.Shell;
using Microsoft.VisualStudio.Text.Editor;
using OleMessage = Microsoft.VisualStudio.OLE.Interop.MSG;
using Task = System.Threading.Tasks.Task;

namespace CodeBase
{
    /// <summary>
    /// The small menu at the caret: a choice, or what is related to a name. It is there at once; the parts that take the
    /// server longer come one after the other, and their questions end when the menu closes.
    ///
    /// Not a ContextMenu of WPF: Visual Studio looks at each key before WPF does and takes arrows and Enter for the editor
    /// behind it. As with the lists of IntelliSense the editor keeps the focus, and this class sees all messages first, as
    /// the "tracking component" of Visual Studio. UI thread.
    /// </summary>
    internal sealed class GotoMenu : IOleComponent
    {
        private const uint WmKeyDown = 0x0100, WmKeyLast = 0x0109, WmSysKeyDown = 0x0104, WmSysKeyLast = 0x0107;
        private const uint WmLeftDown = 0x0201, WmRightDown = 0x0204, WmMiddleDown = 0x0207, WmNcLeftDown = 0x00A1, WmNcRightDown = 0x00A4, WmWheel = 0x020A;
        private const int HoverMs = 200;
        private static readonly ResourceDictionary styles = new ResourceDictionary
        {
            Source = new Uri("/CodeBase.VisualStudio;component/Goto/GotoMenu.xaml", UriKind.Relative)
        };
        private static GotoMenu current;

        private readonly List<Level> levels = new List<Level>();
        private readonly CancellationTokenSource closing = new CancellationTokenSource();
        private readonly DispatcherTimer hover = new DispatcherTimer { Interval = TimeSpan.FromMilliseconds(HoverMs) };
        private IOleComponentManager manager;
        private uint component;
        private int loaded; // so many of the first lines are final

        private GotoMenu()
        {
            hover.Tick += (s, e) =>
            {
                ThreadHelper.ThrowIfNotOnUIThread();
                hover.Stop();
                if (levels.Count > 0 && levels.Last().List.SelectedItem is Row row && row.HasMenu)
                {
                    OpenLevel(row, select: false);
                }
            };
        }

        /// <summary>One list; the second one belongs to the selected line of the first.</summary>
        private sealed class Level
        {
            public Popup Popup;
            public ListBox List;
            public ObservableCollection<Row> Rows;
        }

        /// <summary>An entry as it is shown. Never changes: another one takes its place.</summary>
        private sealed class Row
        {
            public Row(GotoEntry entry)
            {
                Entry = entry;
                Icon = entry.Icon;
                Name = entry.Name;
                Detail = string.IsNullOrEmpty(entry.Detail) ? "" : " " + entry.Detail;
                Where = entry.Load != null ? "..." : entry.Where;
                Path = entry.Target?.Path;
                IsEnabled = entry.Run != null;
            }

            public GotoEntry Entry { get; }
            public ImageMoniker Icon { get; }
            public string Name { get; }
            public string Detail { get; }
            public string Where { get; set; }
            public string Path { get; }
            public bool IsEnabled { get; set; }
            public bool IsTitle => Entry.IsTitle;
            public bool IsLine => Entry.IsLine;
            public IReadOnlyList<GotoEntry> Menu { get; set; }
            public bool HasMenu => Menu != null;
        }

        public static async Task OpenAtCaretAsync(CodeBasePackage package, IReadOnlyList<GotoEntry> entries)
        {
            await package.JoinableTaskFactory.SwitchToMainThreadAsync(package.DisposalToken);
            IWpfTextView view = EditorContext.ActiveView();
            if (view == null || view.IsClosed)
            {
                return;
            }
            view.Caret.EnsureVisible();
            var caret = new Rect(Math.Max(0, view.Caret.Left - view.ViewportLeft), view.Caret.Top - view.ViewportTop, 1, view.Caret.Height);
            Open(entries, view.VisualElement, caret);
        }

        /// <summary>`at`: below this place of the element; null: at the mouse.</summary>
        public static void Open(IReadOnlyList<GotoEntry> entries, UIElement element, Rect? at)
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            current?.Close();
            current = new GotoMenu();
            current.Show(entries, element, at);
        }

        private void Show(IReadOnlyList<GotoEntry> entries, UIElement element, Rect? at)
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            Level level = Add(entries, new Popup
            {
                PlacementTarget = element,
                Placement = at == null ? PlacementMode.MousePoint : PlacementMode.Bottom,
                PlacementRectangle = at ?? Rect.Empty,
            });
            SelectFirst(level);
            manager = Package.GetGlobalService(typeof(SOleComponentManager)) as IOleComponentManager;
            var how = new[]
            {
                new OLECRINFO
                {
                    cbSize = (uint)Marshal.SizeOf(typeof(OLECRINFO)),
                    grfcrf = (uint)(_OLECRF.olecrfPreTranslateAll | _OLECRF.olecrfPreTranslateKeys),
                    grfcadvf = (uint)_OLECADVF.olecadvfModal,
                }
            };
            if (manager != null && manager.FRegisterComponent(this, how, out component) != 0)
            {
                manager.FSetTrackingComponent(component, 1);
            }
            LoadAsync(level, closing.Token).FileAndForget("codebase/menu");
        }

        private void Close()
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            if (current != this)
            {
                return;
            }
            current = null;
            closing.Cancel();
            hover.Stop();
            if (component != 0)
            {
                manager.FSetTrackingComponent(component, 0);
                manager.FRevokeComponent(component);
            }
            CloseBehind(-1);
        }

        // ---- lists ----

        private Level Add(IEnumerable<GotoEntry> entries, Popup popup)
        {
            var level = new Level
            {
                Popup = popup,
                Rows = new ObservableCollection<Row>(entries.Select(e => new Row(e))),
                List = new ListBox { Style = (Style)styles["MenuStyle"] },
            };
            level.List.ItemsSource = level.Rows;
            level.List.MouseMove += (s, e) => OnMouseMove(level, e);
            level.List.PreviewMouseLeftButtonUp += (s, e) =>
            {
                ThreadHelper.ThrowIfNotOnUIThread();
                if (RowAt(e) is Row row)
                {
                    Activate(row);
                }
            };
            popup.Child = level.List;
            popup.StaysOpen = true;
            popup.Focusable = false;
            popup.IsOpen = true;
            levels.Add(level);
            return level;
        }

        private void OpenLevel(Row row, bool select)
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            Level last = levels.Last();
            var item = last.List.ItemContainerGenerator.ContainerFromItem(row) as FrameworkElement;
            Level level = Add(row.Menu, new Popup { PlacementTarget = item ?? (UIElement)last.List, Placement = PlacementMode.Right, VerticalOffset = -2 });
            if (select)
            {
                Step(level, -1, 1);
            }
        }

        private void CloseBehind(int index)
        {
            while (levels.Count > index + 1)
            {
                levels.Last().Popup.IsOpen = false;
                levels.RemoveAt(levels.Count - 1);
            }
        }

        /// <summary>Ready for Enter, but not as long as something may still come above it.</summary>
        private void SelectFirst(Level level)
        {
            int first = level.Rows.ToList().FindIndex(r => r.IsEnabled);
            if (first >= 0 && !level.Rows.Skip(loaded).Take(first - loaded).Any(r => r.Entry.Load != null))
            {
                level.List.SelectedIndex = first;
            }
        }

        private static void Step(Level level, int from, int step)
        {
            int count = level.Rows.Count;
            for (int i = 1; i <= count; i++)
            {
                int at = ((from + i * step) % count + count) % count;
                if (level.Rows[at].IsEnabled)
                {
                    level.List.SelectedIndex = at;
                    level.List.ScrollIntoView(level.List.SelectedItem);
                    return;
                }
            }
        }

        private void Activate(Row row)
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            if (row.HasMenu)
            {
                if (levels.Last().Rows.Contains(row))
                {
                    OpenLevel(row, select: true);
                }
            }
            else if (row.IsEnabled)
            {
                Close();
                row.Entry.Run();
            }
        }

        private static Row RowAt(MouseEventArgs e)
        {
            for (var at = e.OriginalSource as DependencyObject; at != null; at = at is Visual ? VisualTreeHelper.GetParent(at) : LogicalTreeHelper.GetParent(at))
            {
                if (at is ListBoxItem item)
                {
                    return item.IsEnabled ? item.DataContext as Row : null;
                }
            }
            return null;
        }

        private void OnMouseMove(Level level, MouseEventArgs e)
        {
            Row row = RowAt(e);
            if (row == null || level.List.SelectedItem == row)
            {
                return;
            }
            CloseBehind(levels.IndexOf(level));
            level.List.SelectedItem = row;
            hover.Stop();
            if (row.HasMenu)
            {
                hover.Start();
            }
        }

        // ---- what comes later ----

        private async Task LoadAsync(Level level, CancellationToken cancel)
        {
            for (int i = 0; i < level.Rows.Count; i++)
            {
                GotoEntry entry = level.Rows[i].Entry;
                if (entry.Load == null)
                {
                    continue;
                }
                Row row;
                try
                {
                    GotoList found = await Task.Run(() => entry.Load(cancel), cancel);
                    GotoEntry only = found.Total == 1 && found.Entries.Count == 1 ? found.Entries[0] : null;
                    row = only != null
                              ? new Row(new GotoEntry(entry.Name + ": " + only.Name, entry.Icon) { Detail = only.Detail, Where = only.Where, Target = only.Target, Run = only.Run })
                              : new Row(entry)
                              {
                                  Where = found.Total == 0 ? "нет" : found.Total.ToString("N0"),
                                  Menu = found.Entries.Count > 0 ? found.Entries : null,
                                  IsEnabled = found.Entries.Count > 0,
                              };
                }
                catch (OperationCanceledException)
                {
                    return;
                }
                catch (Exception e)
                {
                    Log.Write(entry.Name + ": " + e.Message);
                    row = new Row(entry) { Where = "ошибка, см. журнал" };
                }
                await ThreadHelper.JoinableTaskFactory.SwitchToMainThreadAsync();
                if (cancel.IsCancellationRequested)
                {
                    return;
                }
                bool nothing = level.List.SelectedIndex < 0;
                level.Rows[i] = row;
                loaded = i + 1;
                if (nothing)
                {
                    SelectFirst(level);
                }
            }
        }

        // ---- messages ----

        private void OnKey(Key key)
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            Level last = levels.Last();
            switch (key)
            {
            case Key.Down: Step(last, last.List.SelectedIndex, 1); break;
            case Key.Up: Step(last, last.List.SelectedIndex < 0 ? 0 : last.List.SelectedIndex, -1); break;
            case Key.Home: Step(last, -1, 1); break;
            case Key.End: Step(last, 0, -1); break;
            case Key.Right when last.List.SelectedItem is Row row && row.HasMenu: OpenLevel(row, select: true); break;
            case Key.Left when levels.Count > 1:
            case Key.Escape when levels.Count > 1: CloseBehind(levels.Count - 2); break;
            case Key.Escape: Close(); break;
            case Key.Enter when last.List.SelectedItem is Row row: Activate(row); break;
            }
        }

        int IOleComponent.FPreTranslateMessage(OleMessage[] pMsg)
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            uint message = pMsg[0].message;
            if (message >= WmSysKeyDown && message <= WmSysKeyLast)
            {
                if (message == WmSysKeyDown)
                {
                    Close(); // the menu bar, or another command
                }
                return 0;
            }
            if (message >= WmKeyDown && message <= WmKeyLast)
            {
                if (message == WmKeyDown)
                {
                    OnKey(KeyInterop.KeyFromVirtualKey(pMsg[0].wParam.ToInt32()));
                }
                return 1; // nothing is for the editor as long as the menu is open
            }
            bool click = message == WmLeftDown || message == WmRightDown || message == WmMiddleDown || message == WmNcLeftDown || message == WmNcRightDown || message == WmWheel;
            if (click && !levels.Any(l => (PresentationSource.FromVisual(l.List) as HwndSource)?.Handle == pMsg[0].hwnd))
            {
                Close();
            }
            return 0;
        }

        void IOleComponent.OnAppActivate(int fActive, uint dwOtherThreadID)
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            if (fActive == 0)
            {
                Close();
            }
        }

        void IOleComponent.Terminate()
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            component = 0;
            Close();
        }

        int IOleComponent.FReserved1(uint dwReserved, uint message, IntPtr wParam, IntPtr lParam) => 1;
        int IOleComponent.FDoIdle(uint grfidlef) => 0;
        int IOleComponent.FContinueMessageLoop(uint uReason, IntPtr pvLoopData, OleMessage[] pMsgPeeked) => 1;
        int IOleComponent.FQueryTerminate(int fPromptUser) => 1;
        IntPtr IOleComponent.HwndGetWindow(uint dwWhich, uint dwReserved) => IntPtr.Zero;
        void IOleComponent.OnLoseActivation()
        {
        }
        void IOleComponent.OnEnterState(uint uStateID, int fEnter)
        {
        }
        void IOleComponent.OnActivationChange(IOleComponent pic, int fSameComponent, OLECRINFO[] pcrinfo, int fHostIsActivating, OLECHOSTINFO[] pchostinfo,
                                              uint dwReserved)
        {
        }
    }
}
