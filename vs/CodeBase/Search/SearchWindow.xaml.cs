using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Linq;
using System.Threading;
using System.Threading.Tasks;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Controls.Primitives;
using System.Windows.Input;
using System.Windows.Media;
using System.Windows.Threading;
using Microsoft.VisualStudio.PlatformUI;
using Microsoft.VisualStudio.Shell;
using Microsoft.VisualStudio.Threading;
using Task = System.Threading.Tasks.Task;

namespace CodeBase
{
    /// <summary>A switch above the list; also a key, Alt and a letter. Its state is remembered.</summary>
    internal sealed class SearchSwitch
    {
        public string Name { get; set; }
        public string Title { get; set; }
        public string Tip { get; set; }
        public Key Key { get; set; }

        /// <summary>Read from the background, too.</summary>
        public bool IsOn { get; set; }

        /// <summary>The list is another one when it is switched.</summary>
        public bool Filters { get; set; } = true;
    }

    internal sealed class SearchColumn
    {
        public SearchColumn(string title, double share)
        {
            Title = title;
            Share = share;
        }

        public string Title { get; }

        /// <summary>Of the width of the window.</summary>
        public double Share { get; }
    }

    /// <summary>
    /// The base of the search windows: a text field and below it a list that follows the typing. The field always has the
    /// focus; the arrows, PgUp, PgDn and with Ctrl Home and End move in the list, with Shift they select. A question that
    /// is outdated is cancelled; the old rows stay until the new ones are there, so nothing flickers. First only the best
    /// rows are asked for; when the typing pauses, all that the server gives.
    /// </summary>
    internal abstract partial class SearchWindow : DialogWindow
    {
        private const int FirstRows = 100, MostRows = 1000, MostToOpen = 30, MostTexts = 20;
        private const int AskAgainMs = 500, AskForAllMs = 250;
        private static readonly bool isTracing = Environment.GetEnvironmentVariable("CBM_TRACE") == "1";
        private static readonly Dictionary<string, Memory> memories = new Dictionary<string, Memory>();

        private readonly Stopwatch opening = Stopwatch.StartNew();
        private readonly string name;
        private readonly SearchSwitch[] switches;
        private readonly SearchColumns columns = new SearchColumns();
        private readonly Memory memory;
        private CancellationTokenSource asking = new CancellationTokenSource();
        private Task answer = Task.CompletedTask;
        private SearchItem wanted; // to be selected when it is found: that of the last time
        private int current = -1, anchor; // the row that the arrows start from, and where a selection with Shift began
        private int textBack; // how many texts Ctrl+Z has gone back
        private bool isClosing;

        /// <summary>`uniqueName`: what is remembered is kept under it.</summary>
        protected SearchWindow(CodeBasePackage owner, string uniqueName, string title, SearchColumn[] shownColumns,
                               params SearchSwitch[] shownSwitches)
        {
            Package = owner;
            name = uniqueName;
            switches = shownSwitches;
            if (!memories.TryGetValue(name, out memory))
            {
                memories[name] = memory = new Memory();
            }
            InitializeComponent();
            TraceOpening("made");
            Style = (Style)FindResource("WindowStyle");
            Title = title;
            SearchPlacement.PrepareSize(this, Package.Settings.Recall(name + ".Window"));
            AddColumns(shownColumns);
            AddSwitches();
            List.Tag = columns;
            List.ContextMenu = MakeMenu();

            Query.TextChanged += (s, e) =>
            {
                Hint.Visibility = Query.Text.Length == 0 ? Visibility.Visible : Visibility.Collapsed;
                Ask();
            };
            List.PreviewMouseLeftButtonDown += OnMouse;
            List.PreviewMouseRightButtonDown += OnMouse;
            PreviewKeyDown += OnKey;
            Loaded += (s, e) =>
            {
                TraceOpening("loaded");
                Query.Focus();
            };
            ContentRendered += (s, e) => TraceOpening("drawn");
            Closing += (s, e) => isClosing = true;
            Closed += OnClosed;
        }

        /// <summary>What to open; empty after Escape.</summary>
        public IReadOnlyList<Place> Chosen { get; private set; } = new Place[0];

        /// <summary>Has opened files with Ctrl+Enter.</summary>
        public bool HasOpened { get; private set; }

        /// <summary>Set by Ctrl+F: the references of the chosen row are wanted.</summary>
        public bool WantsReferences { get; private set; }

        protected CodeBasePackage Package { get; }
        protected Workspace Workspace => Package.Workspace;

        /// <summary>Ctrl+A selects all rows, as in lists of files, and not the text.</summary>
        protected virtual bool SelectsAllRows => false;

        /// <summary>Has places in code, whose references can be looked for.</summary>
        protected virtual bool HasSymbols => true;

        /// <summary>
        /// Starts to search before the window is there, with what the editor has to offer. If that is null the last text comes
        /// back with the row that was chosen.
        /// </summary>
        public void Start(string fromEditor)
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            TraceOpening("filled");
            string last = memory.Texts.LastOrDefault();
            string text = fromEditor ?? last ?? "";
            wanted = text == last ? memory.Chosen : null;
            Fill(text);
            if (text.Length == 0)
            {
                Ask(); // no change of the text
            }
        }

        /// <summary>Finds the rows for a text, at most `limit`. Not on the UI thread.</summary>
        protected abstract Task<SearchAnswer> FindAsync(string text, int limit, CancellationToken cancel);

        protected const string FromEditor = "FromEditor";

        /// <summary>The switch "from the editor".</summary>
        public bool StartsFromEditor => switches.Any(one => one.Name == FromEditor && one.IsOn);

        protected SearchSwitch Switch(string switchName) => switches.First(one => one.Name == switchName);

        /// <summary>For the server; "" are all.</summary>
        protected static string Origins(SearchSwitch onlyProject, SearchSwitch noThirdParty) =>
            onlyProject.IsOn ? "project" : noThirdParty.IsOn ? "project,engine,plugin" : "";

        /// <summary>From an event that may come while it is closing already.</summary>
        protected void CloseLater()
        {
            if (!isClosing)
            {
                Close();
            }
        }

        protected void SetHints(string hint, string keys)
        {
            Hint.Text = hint;
            Keys.Text = keys;
        }

        /// <summary>A small window without a title; the size is that of the first time.</summary>
        protected void BeDropDown(double width, double height)
        {
            Width = width;
            Height = height;
            SearchPlacement.PrepareSize(this, Package.Settings.Recall(name + ".Window"));
            WindowStyle = WindowStyle.None;
            ResizeMode = ResizeMode.CanResizeWithGrip;
            Frame.Padding = new Thickness(6);
        }

        protected override void OnSourceInitialized(EventArgs e)
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            base.OnSourceInitialized(e);
            RestorePlace(Package.Settings.Recall(name + ".Window"));
        }

        /// <summary>Moves the window to where it was the last time.</summary>
        protected virtual void RestorePlace(string remembered) => SearchPlacement.Restore(this, remembered);

        protected virtual void OnSwitched(SearchSwitch changed)
        {
        }

        // ---- questions ----

        private void Ask()
        {
            asking.Cancel();
            asking = new CancellationTokenSource();
            answer = AskAsync(Query.Text, FirstRows, false, asking.Token);
        }

        private async Task AskAsync(string text, int limit, bool again, CancellationToken cancel)
        {
            var clock = Stopwatch.StartNew();
            try
            {
                SearchAnswer found = await Task.Run(() => FindAsync(text, limit, cancel), cancel);
                double server = clock.Elapsed.TotalMilliseconds;
                await ThreadHelper.JoinableTaskFactory.SwitchToMainThreadAsync(cancel);
                double here = clock.Elapsed.TotalMilliseconds;
                Show(found, again);
                Trace(text, limit, clock, server, here);
                if (found.IsPreliminary || (found.HasMore && limit < MostRows))
                {
                    AskAgainAsync(text, found.IsPreliminary ? limit : MostRows, found.IsPreliminary ? AskAgainMs : AskForAllMs, cancel)
                        .FileAndForget("codebase/search");
                }
            }
            catch (OperationCanceledException)
            {
                // There is a newer question, or the window has closed.
            }
            catch (Exception e)
            {
                if (!(e is NotReadyException) && !(e is ServerGoneException))
                {
                    Log.Write(Title, e);
                }
                await ThreadHelper.JoinableTaskFactory.SwitchToMainThreadAsync();
                if (!cancel.IsCancellationRequested)
                {
                    Show(new SearchAnswer { Status = e.Message }, false);
                    if (e is NotReadyException)
                    {
                        AskAgainAsync(text, limit, AskAgainMs, cancel).FileAndForget("codebase/search"); // it is being built
                    }
                }
            }
        }

        private async Task AskAgainAsync(string text, int limit, int afterMs, CancellationToken cancel)
        {
            try
            {
                await Task.Delay(afterMs, cancel);
                await AskAsync(text, limit, true, cancel);
            }
            catch (OperationCanceledException)
            {
            }
        }

        private void Show(SearchAnswer found, bool again)
        {
            Status.Text = found.Status;
            var old = List.ItemsSource as IReadOnlyList<SearchItem> ?? new SearchItem[0];
            int same = 0;
            while (same < old.Count && same < found.Items.Count && old[same].IsSame(found.Items[same]))
            {
                same++;
            }
            if (again && same == old.Count && same == found.Items.Count && same > 0)
            {
                return;
            }
            if (again && same == old.Count && same > 0)
            {
                // More rows behind the old ones: nothing that is seen may move.
                int[] selected = List.SelectedItems.Cast<SearchItem>().Select(item => IndexOf(old, item)).ToArray();
                double offset = Scroller()?.VerticalOffset ?? 0;
                List.ItemsSource = found.Items;
                List.UpdateLayout();
                Scroller()?.ScrollToVerticalOffset(offset);
                foreach (int index in selected)
                {
                    List.SelectedItems.Add(found.Items[index]);
                }
                return;
            }
            SearchItem keep = again && current >= 0 && current < old.Count ? old[current] : wanted;
            int row = keep != null ? IndexOf(found.Items, keep) : -1;
            wanted = null;
            List.ItemsSource = found.Items;
            current = -1;
            SelectOnly(row >= 0 ? row : found.Selected, center: row < 0 && found.Selected > 0);
            if (found.Items.Count == 0)
            {
                Preview.Show(null);
            }
        }

        private static int IndexOf(IReadOnlyList<SearchItem> items, SearchItem item)
        {
            for (int i = 0; i < items.Count; i++)
            {
                if (item.IsSame(items[i]))
                {
                    return i;
                }
            }
            return -1;
        }

        /// <summary>For measurements: from the key to the list that is laid out and drawn.</summary>
        private void Trace(string text, int limit, Stopwatch clock, double server, double here)
        {
            if (isTracing)
            {
                double shown = clock.Elapsed.TotalMilliseconds;
#pragma warning disable VSTHRD001, VSTHRD110 // its priority is the point: right behind drawing
                Dispatcher.BeginInvoke(DispatcherPriority.Loaded, new Action(() => Log.Write(
                    $"{name} \"{text}\" {limit}: answer {server:0.0}, taken {here:0.0}, set {shown:0.0}, drawn {clock.Elapsed.TotalMilliseconds:0.0} ms, rows {List.Items.Count}")));
#pragma warning restore VSTHRD001, VSTHRD110
            }
        }

        private void TraceOpening(string step)
        {
            if (isTracing)
            {
                Log.Write($"{name} {step} after {opening.Elapsed.TotalMilliseconds:0} ms");
            }
        }

        // ---- the selection ----

        private void SelectOnly(int index, bool center = false)
        {
            if (List.Items.Count == 0)
            {
                return;
            }
            current = anchor = Math.Max(0, Math.Min(index, List.Items.Count - 1));
            List.SelectedIndex = current;
            if (center && Scroller() is ScrollViewer scroller)
            {
                scroller.ScrollToVerticalOffset(Math.Max(0, current - PageSize() / 2));
            }
            else
            {
                List.ScrollIntoView(List.Items[current]);
            }
            Preview.Show(List.Items[current] as SearchItem);
        }

        /// <summary>All rows from where the selection began to `index`.</summary>
        private void Extend(int index)
        {
            if (List.Items.Count == 0)
            {
                return;
            }
            current = Math.Max(0, Math.Min(index, List.Items.Count - 1));
            List.SelectedItems.Clear();
            for (int i = Math.Min(anchor, current); i <= Math.Max(anchor, current); i++)
            {
                List.SelectedItems.Add(List.Items[i]);
            }
            List.ScrollIntoView(List.Items[current]);
            Preview.Show(List.Items[current] as SearchItem);
        }

        private void Move(int index, bool extend)
        {
            if (extend)
            {
                Extend(index);
            }
            else
            {
                SelectOnly(index);
            }
        }

        private List<SearchItem> Selected()
        {
            var selected = List.SelectedItems.Cast<SearchItem>().ToList();
            return selected.Count < 2 ? selected : List.Items.Cast<SearchItem>().Where(selected.Contains).ToList();
        }

        private int PageSize()
        {
            var row = List.ItemContainerGenerator.ContainerFromIndex(Math.Max(0, current)) as FrameworkElement
                      ?? (List.Items.Count > 0 ? List.ItemContainerGenerator.ContainerFromIndex(0) as FrameworkElement : null);
            return row == null || row.ActualHeight <= 0 ? 10 : Math.Max(1, (int)(List.ActualHeight / row.ActualHeight) - 1);
        }

        private ScrollViewer Scroller()
        {
            DependencyObject at = List;
            while (at != null && !(at is ScrollViewer))
            {
                at = VisualTreeHelper.GetChildrenCount(at) > 0 ? VisualTreeHelper.GetChild(at, 0) : null;
            }
            return (ScrollViewer)at;
        }

        // ---- keys and mouse ----

        private void OnKey(object sender, KeyEventArgs e)
        {
            Key key = e.Key == Key.System ? e.SystemKey : e.Key;
            bool control = Keyboard.Modifiers == ModifierKeys.Control, shift = Keyboard.Modifiers == ModifierKeys.Shift;
            if (Keyboard.Modifiers == ModifierKeys.Alt)
            {
                e.Handled = OnAlt(key);
                return;
            }
            if (Keyboard.Modifiers != ModifierKeys.None && !control && !shift)
            {
                return;
            }
            bool isEmpty = Query.Text.Length == 0;
            switch (key)
            {
            case Key.Down when !control: Move(current + 1, shift); break;
            case Key.Up when !control: Move(current - 1, shift); break;
            case Key.PageDown when !control: Move(current + PageSize(), shift); break;
            case Key.PageUp when !control: Move(current - PageSize(), shift); break;
            case Key.Home when control || (isEmpty && !shift): SelectOnly(0); break;
            case Key.End when control || (isEmpty && !shift): SelectOnly(int.MaxValue); break;
            case Key.Enter when !shift: ChooseAsync(keep: control).FileAndForget("codebase/search"); break;
            case Key.Escape: Close(); break;
            case Key.A when control && SelectsAllRows: List.SelectAll(); break;
            case Key.C when control && Query.SelectionLength == 0: CopyPlaces(); break;
            case Key.F when control && HasSymbols: ChooseAsync(keep: false, references: true).FileAndForget("codebase/search"); break;
            case Key.Z when control && !Query.CanUndo: GoBackInTexts(); break;
            case Key.Apps: OpenMenu(); break;
            default: return;
            }
            e.Handled = true;
        }

        private bool OnAlt(Key key)
        {
            if (key == Key.O)
            {
                OpenCounterpartAsync().FileAndForget("codebase/search");
                return true;
            }
            ToggleButton button = Switches.Children.OfType<ToggleButton>().FirstOrDefault(b => ((SearchSwitch)b.Tag).Key == key);
            if (button == null)
            {
                return false;
            }
            button.IsChecked = button.IsChecked != true;
            return true;
        }

        private void OnMouse(object sender, MouseButtonEventArgs e)
        {
            var row = e.OriginalSource as DependencyObject;
            while (row is Visual && !(row is ListBoxItem) && row != List)
            {
                row = VisualTreeHelper.GetParent(row);
            }
            if (!(row is ListBoxItem item))
            {
                return; // the scroll bar
            }
            int index = List.ItemContainerGenerator.IndexFromContainer(item);
            bool control = (Keyboard.Modifiers & ModifierKeys.Control) != 0;
            if (e.ChangedButton == MouseButton.Right)
            {
                if (!item.IsSelected)
                {
                    SelectOnly(index);
                }
                return; // the menu comes by itself
            }
            if (e.ClickCount == 2 && !control)
            {
                ChooseAsync(keep: false).FileAndForget("codebase/search");
            }
            else if ((Keyboard.Modifiers & ModifierKeys.Shift) != 0)
            {
                Extend(index);
            }
            else if (control)
            {
                item.IsSelected = !item.IsSelected;
                current = anchor = index;
            }
            else
            {
                SelectOnly(index);
            }
            e.Handled = true;
        }

        private ContextMenu MakeMenu()
        {
            var menu = new ContextMenu { Style = (Style)FindResource("SearchMenuStyle") };
            Add("Открыть", "Enter", () => ChooseAsync(keep: false));
            Add("Открыть и оставить окно", "Ctrl+Enter", () => ChooseAsync(keep: true));
            Add("Открыть парный файл", "Alt+O", OpenCounterpartAsync);
            if (HasSymbols)
            {
                Add("Найти ссылки", "Ctrl+F", () => ChooseAsync(keep: false, references: true));
            }
            Add("Копировать путь", "Ctrl+C", () =>
            {
                CopyPlaces();
                return Task.CompletedTask;
            });
            return menu;

            void Add(string title, string key, Func<Task> run)
            {
                var item = new MenuItem { Header = title, InputGestureText = key, Style = (Style)FindResource("SearchMenuItemStyle") };
                item.Click += (s, e) => run().FileAndForget("codebase/search");
                menu.Items.Add(item);
            }
        }

        private void OpenMenu()
        {
            List.ContextMenu.PlacementTarget = List;
            List.ContextMenu.Placement = PlacementMode.Center;
            List.ContextMenu.IsOpen = true;
        }

        private void CopyPlaces()
        {
            List<SearchItem> selected = Selected();
            if (selected.Count == 0)
            {
                return;
            }
            try
            {
                Clipboard.SetText(string.Join(Environment.NewLine, selected.Select(
                    item => HasSymbols ? $"{item.Target.Path}:{item.Target.Line}" : item.Target.Path)));
                Status.Text = "Скопировано: " + selected.Count;
            }
            catch (System.Runtime.InteropServices.COMException e)
            {
                Status.Text = "Буфер обмена занят: " + e.Message;
            }
        }

        // ---- opening ----

        /// <summary>Enter right behind the last letter means the list for this letter, not the one before.</summary>
        private async Task ChooseAsync(bool keep, bool references = false)
        {
            Task asked;
            do
            {
                asked = answer;
#pragma warning disable VSTHRD003 // started here, on this thread
                await asked;
#pragma warning restore VSTHRD003
            } while (asked != answer);
            List<SearchItem> selected = Selected();
            if (isClosing || selected.Count == 0)
            {
                return;
            }
            if (selected.Count > MostToOpen)
            {
                Status.Text = $"Выбрано {selected.Count}, за один раз открываю не больше {MostToOpen}";
                return;
            }
            memory.Chosen = List.Items[Math.Max(0, current)] as SearchItem;
            RememberText();
            WantsReferences = references;
            await OpenAsync(selected.Select(item => item.Target).ToArray(), keep && !references);
        }

        private async Task OpenCounterpartAsync()
        {
            if (!(List.SelectedItem is SearchItem item))
            {
                return;
            }
            string text = Query.Text;
            try
            {
                string path = (await SearchCounterpart.FindAsync(Workspace, item.Target.Path, CancellationToken.None)).FirstOrDefault();
                await ThreadHelper.JoinableTaskFactory.SwitchToMainThreadAsync();
                if (path == null)
                {
                    Status.Text = "Парного файла нет: " + System.IO.Path.GetFileName(item.Target.Path);
                }
                else if (!isClosing && text == Query.Text)
                {
                    memory.Chosen = item;
                    RememberText();
                    await OpenAsync(new[] { new Place(path, 1, 1) }, keep: false);
                }
            }
            catch (Exception e) when (e is ServerErrorException || e is ServerGoneException || e is NotReadyException)
            {
                await ThreadHelper.JoinableTaskFactory.SwitchToMainThreadAsync();
                Status.Text = e.Message;
            }
        }

        private async Task OpenAsync(Place[] places, bool keep)
        {
            await ThreadHelper.JoinableTaskFactory.SwitchToMainThreadAsync();
            if (!keep)
            {
                Chosen = places;
                Close();
                return;
            }
            HasOpened = true;
            try
            {
                foreach (Place place in places)
                {
                    await Package.Navigator.JumpAsync(place);
                }
                await ThreadHelper.JoinableTaskFactory.SwitchToMainThreadAsync();
                Status.Text = places.Length == 1 ? "Открыт " + System.IO.Path.GetFileName(places[0].Path) : "Открыто файлов: " + places.Length;
            }
            catch (Exception e) when (!(e is OperationCanceledException))
            {
                Log.Write("Не открывается", e);
                await ThreadHelper.JoinableTaskFactory.SwitchToMainThreadAsync();
                Status.Text = e.Message;
            }
            if (!isClosing)
            {
                Activate();
                Query.Focus();
            }
        }

        // ---- what is remembered ----

        private void RememberText()
        {
            string text = Query.Text.Trim();
            if (text.Length > 0)
            {
                memory.Texts.Remove(text);
                memory.Texts.Add(text);
                if (memory.Texts.Count > MostTexts)
                {
                    memory.Texts.RemoveAt(0);
                }
            }
        }

        /// <summary>Ctrl+Z with nothing to undo: the texts of the times before.</summary>
        private void GoBackInTexts()
        {
            int count = memory.Texts.Count;
            if (count > 0 && Query.Text == memory.Texts[count - 1 - Math.Min(textBack, count - 1)])
            {
                textBack++;
            }
            if (textBack < count)
            {
                Fill(memory.Texts[count - 1 - textBack]);
            }
        }

        private void Fill(string text)
        {
            Query.Text = text;
            Query.SelectAll();
            Query.IsUndoEnabled = false; // forgets the change, so that the next Ctrl+Z goes back in the texts
            Query.IsUndoEnabled = true;
        }

        private void OnClosed(object sender, EventArgs e)
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            asking.Cancel();
            RememberText();
            double all = Header.ColumnDefinitions.Sum(column => column.Width.Value);
            if (all > 0)
            {
                Package.Settings.Remember(name + ".Columns", string.Join(";", Header.ColumnDefinitions.Select(
                    column => (column.Width.Value / all).ToString("0.0000", System.Globalization.CultureInfo.InvariantCulture))));
            }
        }

        protected override void OnClosing(System.ComponentModel.CancelEventArgs e)
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            base.OnClosing(e);
            Package.Settings.Remember(name + ".Window", SearchPlacement.Of(this));
        }

        // ---- the parts of the window ----

        private void AddSwitches()
        {
            foreach (SearchSwitch one in switches)
            {
                string known = Package.Settings.Recall(name + "." + one.Name);
                one.IsOn = known == "" ? one.IsOn : known == "1";
                var button = new ToggleButton
                {
                    Content = one.Title,
                    Tag = one,
                    IsChecked = one.IsOn,
                    ToolTip = $"{one.Tip} (Alt+{one.Key})",
                    Style = (Style)FindResource("SearchToggleStyle")
                };
                button.Checked += OnSwitch;
                button.Unchecked += OnSwitch;
                Switches.Children.Add(button);
            }
        }

        private void OnSwitch(object sender, RoutedEventArgs e)
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            var button = (ToggleButton)sender;
            var one = (SearchSwitch)button.Tag;
            one.IsOn = button.IsChecked == true;
            Package.Settings.Remember(name + "." + one.Name, one.IsOn ? "1" : "0");
            OnSwitched(one);
            if (one.Filters)
            {
                wanted = current >= 0 && current < List.Items.Count ? List.Items[current] as SearchItem : null;
                Ask();
            }
        }

        private void AddColumns(SearchColumn[] shown)
        {
            string[] known = Package.Settings.Recall(name + ".Columns").Split(';');
            for (int i = 0; i < shown.Length; i++)
            {
                double share = shown[i].Share;
                if (known.Length == shown.Length
                    && double.TryParse(known[i], System.Globalization.NumberStyles.Float,
                                       System.Globalization.CultureInfo.InvariantCulture, out double last) && last > 0.01 && last < 1)
                {
                    share = last;
                }
                Header.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(share, GridUnitType.Star), MinWidth = 36 });
                var title = new TextBlock
                {
                    Text = shown[i].Title,
                    Margin = new Thickness(i == 0 ? 22 : 0, 0, 10, 0),
                    Style = (Style)FindResource("StatusStyle")
                };
                Grid.SetColumn(title, i);
                Header.Children.Add(title);
                if (i + 1 < shown.Length)
                {
                    var splitter = new GridSplitter { Style = (Style)FindResource("SearchSplitterStyle") };
                    Grid.SetColumn(splitter, i);
                    Header.Children.Add(splitter);
                }
            }
            Header.LayoutUpdated += (s, e) => columns.Set(Header.ColumnDefinitions.Select(column => column.ActualWidth).ToArray());
        }

        /// <summary>Until Visual Studio is closed: the texts, the last one at the end, and the row that was opened.</summary>
        private sealed class Memory
        {
            public List<string> Texts { get; } = new List<string>();
            public SearchItem Chosen { get; set; }
        }
    }
}
