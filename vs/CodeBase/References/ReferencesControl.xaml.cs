using System;
using System.Collections.Generic;
using System.Collections.ObjectModel;
using System.ComponentModel;
using System.Linq;
using System.Text;
using System.Threading;
using System.Threading.Tasks;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Controls.Primitives;
using System.Windows.Data;
using System.Windows.Documents;
using System.Windows.Input;
using System.Windows.Media;
using Microsoft.VisualStudio.Imaging;
using Microsoft.VisualStudio.Shell;
using Newtonsoft.Json.Linq;
using Task = System.Threading.Tasks.Task;

namespace CodeBase
{
    /// <summary>
    /// The inside of the window with the results: the last searches, switches for what is shown, the places as a tree,
    /// below it the numbers, what may be missing, and what an agent would have got. The letters of the switches are those
    /// that the other extension has in its window. UI thread; the rows are made in the background.
    /// </summary>
    internal sealed partial class ReferencesControl : UserControl
    {
        private const int MostSearches = 12;

        public static readonly IValueConverter LeftMargin = new MarginConverter();
        public static readonly DependencyProperty ShowsDetailsProperty =
            DependencyProperty.Register(nameof(ShowsDetails), typeof(bool), typeof(ReferencesControl), new PropertyMetadata(true));
        public static readonly DependencyProperty FunctionWidthProperty =
            DependencyProperty.Register(nameof(FunctionWidth), typeof(GridLength), typeof(ReferencesControl), new PropertyMetadata(new GridLength(3, GridUnitType.Star)));

        private readonly CodeBasePackage package;
        private readonly ObservableCollection<View> views = new ObservableCollection<View>();
        private readonly List<Switch> switches = new List<Switch>();
        private View current;
        private bool updating, building, buildAgain;
        private int jumps;

        public ReferencesControl(CodeBasePackage owner)
        {
            package = owner;
            InitializeComponent();
            History.ItemsSource = views;
            MakeSwitches();
            Previous.Click += (s, e) => Move(-1);
            Next.Click += (s, e) => Move(1);
            Repeat.Click += (s, e) => RepeatSearch();
            Stop.Click += (s, e) => current?.Search.Stop();
            ExpandAll.Click += (s, e) => SetAllOpen(true);
            CollapseAll.Click += (s, e) => SetAllOpen(false);
            History.SelectionChanged += (s, e) => { if (!updating && History.SelectedItem is View view) { Select(view); } };
            Relation.SelectionChanged += OnRelation;
            FilterText.TextChanged += OnFilterText;
            FilterText.PreviewKeyDown += OnFilterKey;
            ShowAgent.Checked += (s, e) => ShowAgentText();
            ShowAgent.Unchecked += (s, e) => ShowAgentText();
            Notes.MouseLeftButtonUp += (s, e) => // all of it, or one line
                Notes.TextWrapping = Notes.TextWrapping == TextWrapping.Wrap ? TextWrapping.NoWrap : TextWrapping.Wrap;
            CopyAgent.Click += (s, e) => Copy(AgentCopy());
            Report.Click += (s, e) => package.JoinableTaskFactory.RunAsync(() => ReferencesCommands.ReportAsync(package, current?.Search.Record)).FileAndForget("codebase/report");
            List.MouseDoubleClick += OnDoubleClick;
            List.PreviewMouseLeftButtonDown += OnMouseDown;
            List.PreviewMouseRightButtonDown += OnRightDown;
            List.PreviewKeyDown += (s, e) =>
            {
                ThreadHelper.ThrowIfNotOnUIThread();
                e.Handled = HandleKey(e.Key == Key.System ? e.SystemKey : e.Key);
            };
            List.SelectionChanged += (s, e) =>
            {
                if (!updating && current != null && List.SelectedItem is ReferencesPlaceRow row)
                {
                    current.Current = row.Place;
                }
            };
            ShowState();
        }

        /// <summary>Line numbers and functions.</summary>
        public bool ShowsDetails
        {
            get => (bool)GetValue(ShowsDetailsProperty);
            set
            {
                SetValue(ShowsDetailsProperty, value);
                SetValue(FunctionWidthProperty, value ? new GridLength(3, GridUnitType.Star) : new GridLength(0));
            }
        }

        public GridLength FunctionWidth => (GridLength)GetValue(FunctionWidthProperty);

        /// <summary>A search and how the user looks at it.</summary>
        private sealed class View : INotifyPropertyChanged
        {
            public event PropertyChangedEventHandler PropertyChanged;
            public void Tell() => PropertyChanged?.Invoke(this, new PropertyChangedEventArgs(nameof(Title)));
            public ReferencesSearch Search { get; set; }
            public ReferencesFilter Filter { get; } = new ReferencesFilter();
            public HashSet<string> Closed { get; } = new HashSet<string>();
            public ReferencesTree Tree { get; set; }
            public ReferencePlace Current { get; set; }
            public bool WasShown { get; set; }
            public bool AsksAgent { get; set; }
            public string Title => Search.Title;
        }

        /// <summary>Shows a new search and starts it.</summary>
        public void Show(ReferencesSearch search)
        {
            var view = new View { Search = search };
            search.Changed += () => package.JoinableTaskFactory.RunAsync(async () =>
            {
                await package.JoinableTaskFactory.SwitchToMainThreadAsync(package.DisposalToken);
                OnChanged(view);
            }).FileAndForget("codebase/references");
            if (current != null)
            {
                current.Search.Stop(); // the server answers one after the other
            }
            views.Insert(0, view);
            while (views.Count > MostSearches)
            {
                views.RemoveAt(views.Count - 1);
            }
            Select(view);
            search.Start();
        }

        /// <summary>As soon as the window has taken the focus: then arrows, Enter and the letters of the switches work.</summary>
        public void FocusList()
        {
#pragma warning disable VSTHRD001, VSTHRD110 // later on this thread, and nobody waits for it
            Dispatcher.BeginInvoke(System.Windows.Threading.DispatcherPriority.Input, new Action(() => List.Focus()));
#pragma warning restore VSTHRD001, VSTHRD110
        }

        // ---- the current search ----

        private void Select(View view)
        {
            current = view;
            updating = true;
            History.SelectedItem = view;
            Relation.ItemsSource = view.Search.Relations;
            Relation.SelectedItem = view.Search.Relations.FirstOrDefault(r => r.Key == view.Search.Question.Relation);
            Relation.IsEnabled = view.Search.Relations.Count > 1;
            FilterText.Text = view.Filter.Text;
            updating = false;
            List.ItemsSource = view.Tree?.Rows;
            SelectPlace(view.Current);
            ShowState();
            Rebuild();
        }

        private void OnChanged(View view)
        {
            view.Tell();
            if (view != current)
            {
                return; // its rows are made when it is selected
            }
            ShowState();
            Rebuild();
        }

        private void RepeatSearch()
        {
            if (current != null)
            {
                current.AsksAgent = false;
                current.Search.Repeat();
            }
        }

        private void OnRelation(object sender, SelectionChangedEventArgs e)
        {
            if (!updating && current != null && Relation.SelectedItem is KeyValuePair<string, string> relation)
            {
                ShowRelation(relation.Key);
            }
        }

        private void ShowRelation(string relation) =>
            Show(new ReferencesSearch(package, current.Search.Question.With(relation), current.Search.Meaning));

        // ---- rows ----

        /// <summary>Makes the rows anew in the background. While that runs, one more wish is remembered, not each.</summary>
        private void Rebuild()
        {
            if (building)
            {
                buildAgain = true;
                return;
            }
            building = true;
            package.JoinableTaskFactory.RunAsync(async () =>
            {
                try
                {
                    do
                    {
                        buildAgain = false;
                        View view = current;
                        ReferencesFilter filter = view.Filter.Copy();
                        ReferencesTree tree = await Task.Run(() => new ReferencesTree(view.Search.Places(), filter, view.Search.ProjectFolder, package.DisposalToken));
                        await package.JoinableTaskFactory.SwitchToMainThreadAsync(package.DisposalToken);
                        if (view == current)
                        {
                            Take(view, tree);
                        }
                    } while (buildAgain);
                }
                finally
                {
                    building = false;
                }
            }).FileAndForget("codebase/references");
        }

        private void Take(View view, ReferencesTree tree)
        {
            if (view.Search.State == SearchState.Running && tree.Order.Count == 0 && view.Tree != null)
            {
                return; // a repeated search: the old rows stay until there are new ones
            }
            view.Tree = tree;
            bool first = !view.WasShown && view.Search.Head != null;
            if (!view.WasShown && view.Search.Head != null)
            {
                view.WasShown = true;
                if (tree.Counts[(int)Certainty.Exact] + tree.Counts[(int)Certainty.Likely] + tree.Counts[(int)Certainty.ThroughBase] > 0)
                {
                    view.Closed.Add(ReferencesTree.UnresolvedKey);
                }
                ReferencesQuestion asked = view.Search.Question; // in a file that is not saved the line is another one
                view.Current = tree.Order.Where(p => (p.Line == asked.Place.Line || p.Code == asked.Code)
                                                     && string.Equals(view.Search.FullPath(p.Path), asked.Place.Path, StringComparison.OrdinalIgnoreCase))
                                         .OrderBy(p => Math.Abs(p.Line - asked.Place.Line)).FirstOrDefault();
            }
            else if (view.Current != null && !tree.Groups.ContainsKey(view.Current))
            {
                // Repeated, so these are other objects; or the filter leaves it out.
                ReferencePlace old = view.Current;
                view.Current = tree.Order.FirstOrDefault(p => p.Path == old.Path && p.Line >= old.Line) ?? (view.Search.State == SearchState.Running ? old : null);
            }
            Flatten(view);
            if (first)
            {
                SelectPlace(view.Current);
            }
            ShowState();
        }

        private void Flatten(View view)
        {
            int top = (int)(Scroller()?.VerticalOffset ?? 0);
            string group = (List.SelectedItem as ReferencesGroupRow)?.Key;
            view.Tree.Flatten(view.Closed);
            updating = true;
            List.ItemsSource = view.Tree.Rows;
            if (group != null)
            {
                List.SelectedIndex = view.Tree.Rows.FindIndex(r => (r as ReferencesGroupRow)?.Key == group);
            }
            updating = false;
            if (group == null)
            {
                SelectPlace(view.Current, scroll: false);
            }
            Scroller()?.ScrollToVerticalOffset(top);
        }

        private void SelectPlace(ReferencePlace place, bool scroll = true)
        {
            int index = place == null || current?.Tree?.Rows == null ? -1 : current.Tree.Rows.FindIndex(r => (r as ReferencesPlaceRow)?.Place == place);
            updating = true;
            List.SelectedIndex = index;
            updating = false;
            if (index >= 0 && scroll)
            {
                List.ScrollIntoView(List.SelectedItem);
            }
        }

        private void SelectRow(int index)
        {
            int count = List.Items.Count;
            if (count > 0)
            {
                List.SelectedIndex = Math.Max(0, Math.Min(index, count - 1));
                List.ScrollIntoView(List.SelectedItem);
            }
        }

        private void SetOpen(ReferencesGroupRow group, bool open)
        {
            if (open ? current.Closed.Remove(group.Key) : current.Closed.Add(group.Key))
            {
                Flatten(current);
            }
        }

        /// <summary>Closes the files first, then the modules, too.</summary>
        private void SetAllOpen(bool open)
        {
            if (current?.Tree == null)
            {
                return;
            }
            if (open)
            {
                current.Closed.Clear();
            }
            else
            {
                string[] files = current.Tree.Keys.Where(k => k.Contains("f:")).ToArray();
                bool closed = files.All(current.Closed.Contains);
                current.Closed.UnionWith(closed ? current.Tree.Keys : (IEnumerable<string>)files);
            }
            Flatten(current);
            List.ScrollIntoView(List.SelectedItem);
        }

        private ScrollViewer Scroller()
        {
            DependencyObject at = List;
            while (at != null && !(at is ScrollViewer))
            {
                at = VisualTreeHelper.GetChildrenCount(at) > 0 ? VisualTreeHelper.GetChild(at, 0) : null;
            }
            return at as ScrollViewer;
        }

        // ---- jumps ----

        /// <summary>Opens the next (1) or previous (-1) place, starting from where the search was asked.</summary>
        public void Move(int step)
        {
            ReferencesTree tree = current?.Tree;
            if (tree == null || tree.Order.Count == 0)
            {
                return;
            }
            int at = current.Current == null ? (step > 0 ? -1 : tree.Order.Count) : tree.Order.IndexOf(current.Current);
            for (at += step; at >= 0 && at < tree.Order.Count; at += step)
            {
                ReferencePlace place = tree.Order[at];
                if (place.Certainty == Certainty.Unresolved && current.Closed.Contains(ReferencesTree.UnresolvedKey))
                {
                    continue; // whoever wants to see them opens that part
                }
                Jump(place);
                return;
            }
            package.StatusBar.Show("CodeBase: " + (step > 0 ? "это последнее место" : "это первое место"));
        }

        private void Jump(ReferencePlace place)
        {
            View view = current;
            view.Current = place;
            if (view.Tree.Groups.TryGetValue(place, out string[] groups) && groups.Count(view.Closed.Remove) > 0)
            {
                Flatten(view);
            }
            SelectPlace(place);
            int jump = ++jumps;
            package.JoinableTaskFactory.RunAsync(async () =>
            {
                try
                {
                    Place target = await OpenText.FindAgainAsync(package, new Place(view.Search.FullPath(place.Path), place.Line, place.Column), place.Code);
                    await package.JoinableTaskFactory.SwitchToMainThreadAsync(package.DisposalToken);
                    if (jump == jumps) // F8 was not pressed again
                    {
                        await package.Navigator.JumpAsync(target);
                    }
                }
                catch (Exception e) when (!(e is OperationCanceledException))
                {
                    Log.Write("Переход: " + e.Message);
                    package.StatusBar.Show("CodeBase: " + e.Message);
                }
            }).FileAndForget("codebase/references");
        }

        private void Open(object row)
        {
            if (row is ReferencesPlaceRow place)
            {
                Jump(place.Place);
            }
            else if (row is ReferencesGroupRow group)
            {
                SetOpen(group, !group.IsExpanded);
            }
        }

        // ---- keys and mouse ----

        /// <summary>
        /// The keys of the list. The window asks this before Visual Studio takes F5 for the debugger; see ReferencesWindow.
        /// </summary>
        public bool HandleKey(Key key)
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            ModifierKeys with = Keyboard.Modifiers;
            bool plain = with == ModifierKeys.None, control = with == ModifierKeys.Control;
            if (current == null)
            {
                return false;
            }
            if (key == Key.F5 && plain)
            {
                RepeatSearch();
                return true;
            }
            if (key == Key.F3 && (plain || with == ModifierKeys.Shift))
            {
                Move(plain ? 1 : -1);
                return true;
            }
            if (key == Key.F && control)
            {
                FilterText.Focus();
                FilterText.SelectAll();
                return true;
            }
            if (key == Key.Cancel)
            {
                current.Search.Stop();
                return true;
            }
            if (key == Key.Escape && plain && FilterText.IsKeyboardFocusWithin)
            {
                LeaveFilter();
                return true;
            }
            if (!List.IsKeyboardFocusWithin)
            {
                return false;
            }
            int at = List.SelectedIndex;
            object row = List.SelectedItem;
            switch (key)
            {
            case Key.Down when plain: SelectRow(at + 1); return true;
            case Key.Up when plain: SelectRow(at - 1); return true;
            case Key.PageDown when plain: SelectRow(at + PageSize()); return true;
            case Key.PageUp when plain: SelectRow(at - PageSize()); return true;
            case Key.Home when plain || control: SelectRow(0); return true;
            case Key.End when plain || control: SelectRow(int.MaxValue); return true;
            case Key.Enter when plain: Open(row); return true;
            case Key.Right when control: SetAllOpen(true); return true;
            case Key.Left when control: SetAllOpen(false); return true;
            case Key.Right when plain && row is ReferencesGroupRow group:
                if (group.IsExpanded)
                {
                    SelectRow(at + 1);
                }
                else
                {
                    SetOpen(group, true);
                }
                return true;
            case Key.Left when plain && row is ReferencesRow inner:
                if (inner is ReferencesGroupRow open && open.IsExpanded)
                {
                    SetOpen(open, false);
                }
                else
                {
                    int parent = current.Tree.Rows.FindLastIndex(at, r => r.Level < inner.Level);
                    SelectRow(parent >= 0 ? parent : at);
                }
                return true;
            case Key.Delete when plain: Remove(row); return true;
            case Key.C when control: Copy(TextOf(row)); return true;
            case Key.Apps: OpenMenu(row); return true;
            case Key.F10 when with == ModifierKeys.Shift: OpenMenu(row); return true;
            }
            return plain && Toggle(key);
        }

        private int PageSize()
        {
            var row = List.ItemContainerGenerator.ContainerFromIndex(List.SelectedIndex) as FrameworkElement;
            return row == null || row.ActualHeight <= 0 ? 10 : Math.Max(1, (int)(List.ActualHeight / row.ActualHeight) - 1);
        }

        private static T Above<T>(object from, Func<T, bool> fits = null) where T : FrameworkElement
        {
            for (var at = from as DependencyObject; at != null; at = at is Visual ? VisualTreeHelper.GetParent(at) : LogicalTreeHelper.GetParent(at))
            {
                if (at is T found && (fits == null || fits(found)))
                {
                    return found;
                }
            }
            return null;
        }

        private void OnMouseDown(object sender, MouseButtonEventArgs e)
        {
            List.Focus();
            if (Above<Border>(e.OriginalSource, b => (b.Tag as string) == "Arrow")?.DataContext is ReferencesGroupRow group)
            {
                List.SelectedItem = group;
                SetOpen(group, !group.IsExpanded);
                e.Handled = true;
            }
        }

        private void OnDoubleClick(object sender, MouseButtonEventArgs e)
        {
            if (e.ChangedButton == MouseButton.Left && Above<ListBoxItem>(e.OriginalSource) is ListBoxItem item)
            {
                Open(item.DataContext);
                e.Handled = true;
            }
        }

        private void OnRightDown(object sender, MouseButtonEventArgs e)
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            List.Focus();
            if (Above<ListBoxItem>(e.OriginalSource) is ListBoxItem item)
            {
                List.SelectedItem = item.DataContext;
                OpenMenu(item.DataContext, atMouse: true);
                e.Handled = true;
            }
        }

        private void OpenMenu(object row, bool atMouse = false)
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            if (row == null)
            {
                return;
            }
            var entries = new List<GotoEntry>();
            if (row is ReferencesPlaceRow place)
            {
                entries.Add(new GotoEntry("Перейти", KnownMonikers.GoToReference) { Where = "Enter", Run = () => Jump(place.Place) });
                if (place.Place.In != null && place.Place.Certainty != Certainty.Declaration)
                {
                    entries.Add(new GotoEntry("Кто вызывает " + place.Place.In, KnownMonikers.CallTo) { Run = () => AskAround(place.Place, ReferencesQuestion.Callers) });
                    entries.Add(new GotoEntry("Все использования " + place.Place.In, KnownMonikers.GoToReference) { Run = () => AskAround(place.Place, ReferencesQuestion.Uses) });
                }
                entries.Add(GotoEntry.Line());
            }
            entries.Add(new GotoEntry("Копировать", KnownMonikers.Copy) { Where = "Ctrl+C", Run = () => Copy(TextOf(row)) });
            entries.Add(new GotoEntry("Копировать весь список", KnownMonikers.CopyItem) { Run = CopyAll });
            entries.Add(new GotoEntry("Убрать из списка", KnownMonikers.HideMember) { Where = "Del", Run = () => Remove(row) });
            entries.Add(GotoEntry.Line());
            entries.Add(new GotoEntry("Сообщить об ошибке ответа", KnownMonikers.Bug)
            {
                Run = () => package.JoinableTaskFactory.RunAsync(() => ReferencesCommands.ReportAsync(package, current?.Search.Record)).FileAndForget("codebase/report"),
            });
            var item = List.ItemContainerGenerator.ContainerFromItem(row) as FrameworkElement;
            GotoMenu.Open(entries, item ?? List, atMouse ? (Rect?)null : new Rect(40, 0, 1, item?.ActualHeight ?? 0));
        }

        /// <summary>Asks about the function around a place.</summary>
        private void AskAround(ReferencePlace place, string relation)
        {
            ReferencesSearch search = current.Search;
            package.JoinableTaskFactory.RunAsync(() => ReferencesCommands.GuardAsync(package, async () =>
            {
                string path = search.FullPath(place.Path);
                JObject outline = await package.Workspace.AskAsync("editor/outline", new { path }, package.DisposalToken);
                JToken around = (outline["symbols"] ?? new JArray())
                    .Where(s => (int)s["line"] <= place.Line && place.Line <= (int)s["end_line"] && place.In.EndsWith((string)s["name"], StringComparison.Ordinal))
                    .OrderBy(s => (int)s["end_line"] - (int)s["line"]).FirstOrDefault()
                    ?? throw new ServerErrorException(0, "в файле не найдена " + place.In);
                await ReferencesCommands.FindAsync(package, new ReferencesQuestion(new Place(path, (int)around["line"], (int?)around["column"] ?? 0),
                                                                                 (string)around["name"], null, relation));
            })).FileAndForget("codebase/references");
        }

        private void Remove(object row)
        {
            if (row is ReferencesPlaceRow place)
            {
                place.Place.IsHidden = true;
            }
            else if (row is ReferencesGroupRow group)
            {
                foreach (KeyValuePair<ReferencePlace, string[]> one in current.Tree.Groups.Where(g => g.Value.Contains(group.Key)))
                {
                    one.Key.IsHidden = true;
                }
            }
            int at = List.SelectedIndex;
            // The next line takes the place of this one.
            current.Current = current.Tree.Rows.Skip(at + 1).OfType<ReferencesPlaceRow>().FirstOrDefault(r => !r.Place.IsHidden)?.Place;
            List.SelectedIndex = -1;
            Rebuild();
        }

        // ---- copies ----

        private string TextOf(object row)
        {
            if (row is ReferencesPlaceRow place)
            {
                return $"{current.Search.FullPath(place.Place.Path)}({place.Line}): {place.Place.Code}";
            }
            return row is ReferencesGroupRow group ? (group.Path != null ? current.Search.FullPath(group.Path) : group.Detail) : "";
        }

        private void CopyAll()
        {
            var text = new StringBuilder(current.Search.Title + "\r\n");
            foreach (ReferencePlace p in current.Tree.Order)
            {
                text.Append($"{current.Search.FullPath(p.Path)}({p.Line}): {p.Code}\r\n");
            }
            Copy(text.ToString());
        }

        private string AgentCopy()
        {
            AgentAnswer agent = current?.Search.Record?.Agent;
            return agent == null || agent.Request == "" ? current?.Search.Record?.Text() : agent.Request + "\r\n\r\n" + agent.Text;
        }

        private void Copy(string text) => ReferencesCommands.Copy(package, text);

        // ---- filter ----

        private sealed class Switch
        {
            public ToggleButton Button;
            public Key Key;
            public string Name;
            public Func<ReferencesTree, int> Count; // null: always there
            public string Total;                    // its number in the answer, which knows also what is not loaded
            public Func<bool> Get;
            public Action<bool> Set;
            public bool OnlyShown; // does not change which rows there are
        }

        private void MakeSwitches()
        {
            AddCertainty(Key.D, "Объявления", "Определения и объявления самого имени", Certainty.Declaration, null);
            AddCertainty(Key.None, "Точно", "Место точно означает это имя", Certainty.Exact, "exact");
            AddCertainty(Key.O, "Через базовый класс", "Вызов через базовый класс, который может прийти сюда", Certainty.ThroughBase, "through_base");
            AddCertainty(Key.None, "Вероятно", "Было несколько кандидатов, взят лучший (G — вместе с неясными)", Certainty.Likely, "likely");
            AddCertainty(Key.G, "Неясно", "Выяснить не удалось; причина стоит у каждого места", Certainty.Unresolved, "unresolved");
            Add(Key.R, "Чтение", "Места, которые не меняют значение", ReferencesCode.ReadBrush, t => t.WriteCount > 0 ? Uses(t) - t.WriteCount : 0,
                () => current.Filter.Reads, on => current.Filter.Reads = on);
            Add(Key.W, "Запись", "Места, которые меняют значение", ReferencesCode.WriteBrush, t => t.WriteCount,
                () => current.Filter.Writes, on => current.Filter.Writes = on);
            Add(Key.P, "Только проект", "Только файлы игрового проекта", null, null,
                () => current.Filter.Folder != null, on => current.Filter.Folder = on ? current.Search.ProjectFolder : null);
            Add(Key.L, "Строки и функции", "Показывать номера строк и функции", null, null, () => ShowsDetails, on => ShowsDetails = on);
            switches.Last().OnlyShown = true;
        }

        private static int Uses(ReferencesTree tree) =>
            tree.Counts[(int)Certainty.Exact] + tree.Counts[(int)Certainty.Likely] + tree.Counts[(int)Certainty.ThroughBase];

        private void AddCertainty(Key key, string name, string help, Certainty certainty, string total)
        {
            Add(key, name, help, certainty == Certainty.Declaration ? ReferencesCode.DeclarationBrush : null, t => t.Counts[(int)certainty],
                () => !current.Filter.Without.Contains(certainty),
                on => { if (on) { current.Filter.Without.Remove(certainty); } else { current.Filter.Without.Add(certainty); } });
            switches.Last().Total = total;
        }

        private void Add(Key key, string name, string help, Brush colour, Func<ReferencesTree, int> count, Func<bool> get, Action<bool> set)
        {
            var text = new TextBlock { VerticalAlignment = VerticalAlignment.Center };
            var content = new StackPanel { Orientation = Orientation.Horizontal };
            if (colour != null)
            {
                content.Children.Add(new Border { Background = colour, Width = 10, Height = 10, Margin = new Thickness(0, 0, 5, 0), VerticalAlignment = VerticalAlignment.Center });
            }
            content.Children.Add(text);
            var button = new ToggleButton
            {
                Style = (Style)FindResource("SwitchStyle"),
                Content = content,
                ToolTip = help + (key != Key.None ? $" (клавиша {key} в списке)" : ""),
            };
            System.Windows.Automation.AutomationProperties.SetName(button, name);
            var one = new Switch { Button = button, Key = key, Name = name, Count = count, Get = get, Set = set };
            RoutedEventHandler turned = (s, e) =>
            {
                if (!updating)
                {
                    Turn(one, button.IsChecked == true);
                }
            };
            button.Checked += turned;
            button.Unchecked += turned;
            switches.Add(one);
            Switches.Children.Add(button);
        }

        private void Turn(Switch one, bool on)
        {
            if (current == null)
            {
                return;
            }
            one.Set(on);
            ShowSwitches();
            if (!one.OnlyShown)
            {
                Rebuild();
            }
        }

        private bool Toggle(Key key)
        {
            Switch[] fit = switches.Where(s => s.Key == key && s.Button.Visibility == Visibility.Visible).ToArray();
            if (key == Key.G) // "unknown or guessed" is one letter
            {
                fit = fit.Concat(switches.Where(s => s.Name == "Вероятно" && s.Button.Visibility == Visibility.Visible)).ToArray();
            }
            if (fit.Length == 0)
            {
                return false;
            }
            bool on = !fit[0].Get();
            foreach (Switch one in fit)
            {
                Turn(one, on);
            }
            return true;
        }

        private void ShowSwitches()
        {
            Switches.Visibility = current?.Tree != null ? Visibility.Visible : Visibility.Collapsed;
            foreach (Switch one in current?.Tree != null ? switches : new List<Switch>())
            {
                int count = (one.Total != null ? (int?)current.Search.Head?[one.Total] : null) ?? one.Count?.Invoke(current.Tree) ?? 1;
                bool there = count > 0 && (one.Key != Key.P || current.Search.ProjectFolder != null);
                one.Button.Visibility = there ? Visibility.Visible : Visibility.Collapsed;
                updating = true;
                one.Button.IsChecked = one.Get();
                updating = false;
                var text = (TextBlock)((StackPanel)one.Button.Content).Children.OfType<TextBlock>().First();
                text.Text = one.Count != null ? $"{one.Name} {count:N0}" // of the whole answer if that is known
                            : one.Key == Key.P ? $"{one.Name} {current.Search.ProjectFolder?.TrimEnd('/')}"
                                               : one.Name;
            }
        }

        private void OnFilterText(object sender, TextChangedEventArgs e)
        {
            FilterHint.Visibility = FilterText.Text == "" ? Visibility.Visible : Visibility.Collapsed;
            if (!updating && current != null)
            {
                current.Filter.Text = FilterText.Text;
                Rebuild();
            }
        }

        private void OnFilterKey(object sender, KeyEventArgs e)
        {
            if (e.Key == Key.Down || e.Key == Key.Enter)
            {
                GoToList();
                e.Handled = true;
            }
        }

        /// <summary>Escape: empties the filter first, then goes to the list. There it leads to the editor, as in all windows of
        /// Visual Studio.</summary>
        private void LeaveFilter()
        {
            if (FilterText.Text != "")
            {
                FilterText.Text = "";
            }
            else
            {
                GoToList();
            }
        }

        private void GoToList()
        {
            List.Focus();
            if (List.SelectedIndex < 0)
            {
                SelectRow(0);
            }
        }

        // ---- the lines below ----

        private void ShowState()
        {
            ReferencesSearch search = current?.Search;
            Status.Inlines.Clear();
            Notes.Text = "";
            Stop.IsEnabled = search?.State == SearchState.Running;
            Repeat.IsEnabled = ExpandAll.IsEnabled = CollapseAll.IsEnabled = Next.IsEnabled = Previous.IsEnabled = search != null;
            AgentLine.Visibility = search?.Record != null ? Visibility.Visible : Visibility.Collapsed;
            ShowSwitches();
            Empty.Text = search == null ? "Поставьте курсор на имя и нажмите Shift+Alt+F" : "";
            if (search == null)
            {
                return;
            }
            int loaded = search.Loaded;
            if (search.Head != null)
            {
                Status.Inlines.Add(new Run(Counted(search.Total, "место", "места", "мест")) { FontWeight = FontWeights.SemiBold });
                ReferencesTree tree = current.Tree;
                if (tree != null)
                {
                    int shown = tree.Order.Count(p => p.Certainty != Certainty.Declaration);
                    Status.Inlines.Add(shown < loaded ? $", показано {shown:N0}" : loaded == search.Total ? $", {Counted(tree.Files, "файл", "файла", "файлов")}" : "");
                }
            }
            switch (search.State)
            {
            case SearchState.Running:
                Status.Inlines.Add(search.Head == null ? "Ищу..." : $". Загружено {loaded:N0}...");
                break;
            case SearchState.Paused:
            case SearchState.Stopped:
                Status.Inlines.Add(search.State == SearchState.Stopped ? $". Остановлено, загружено {loaded:N0}. " : $". Загружены первые {loaded:N0}. ");
                AddLink("Ещё", () => search.Start());
                Status.Inlines.Add("  ");
                AddLink("Все", () => search.Start(all: true));
                break;
            case SearchState.Failed:
                Status.Inlines.Add((search.Head != null ? ". " : "") + "Не получилось: " + search.Error + ". ");
                AddLink("Повторить", RepeatSearch);
                break;
            }
            if (search.Head == null)
            {
                Empty.Text = search.State == SearchState.Failed && current.Tree == null ? search.Error : "";
                return;
            }
            if ((int?)search.Head["overrides"] is int overrides && overrides > 0 && search.Question.Relation != ReferencesQuestion.Overrides)
            {
                Status.Inlines.Add(". Её переопределяют " + Counted(overrides, "функция", "функции", "функций") + ", вызовы через их классы считаются там: ");
                AddLink("показать", () => ShowRelation(ReferencesQuestion.Overrides));
            }
            Empty.Text = search.State == SearchState.Done && (current.Tree?.Rows == null || current.Tree.Rows.Count == 0)
                             ? (search.Total > 0 ? "Фильтр скрывает все места" : "Таких мест нет") : "";
            Notes.Text = string.Join(". ", ServerText.Notes(search.Head));
            Notes.ToolTip = Notes.Text == "" ? null : new TextBlock { Text = string.Join("\n", ServerText.Notes(search.Head)), TextWrapping = TextWrapping.Wrap, MaxWidth = 900 };
            Notes.Visibility = Notes.Text == "" ? Visibility.Collapsed : Visibility.Visible;
            if (search.State != SearchState.Running)
            {
                AskAgent(current);
            }
            ShowAgentText();
        }

        private void AddLink(string text, Action run)
        {
            var link = new Hyperlink(new Run(text)) { Style = (Style)FindResource("LinkStyle") };
            link.Click += (s, e) => run();
            Status.Inlines.Add(link);
        }

        public static string Counted(int n, string one, string few, string many)
        {
            int last = n % 10, two = n % 100;
            string word = last == 1 && two != 11 ? one : last >= 2 && last <= 4 && (two < 12 || two > 14) ? few : many;
            return $"{n:N0} {word}";
        }

        // ---- what an agent gets ----

        private void AskAgent(View view)
        {
            LastAnswer record = view.Search.Record;
            if (view.AsksAgent || record == null)
            {
                return;
            }
            view.AsksAgent = true;
            package.JoinableTaskFactory.RunAsync(async () =>
            {
                try
                {
                    record.Agent = await Task.Run(() => AgentAnswer.AskAsync(package, view.Search.Meaning, view.Search.Question.Relation, package.DisposalToken));
                }
                catch (Exception e) when (!(e is OperationCanceledException))
                {
                    Log.Write("Вопрос агента: " + e.Message);
                }
                await package.JoinableTaskFactory.SwitchToMainThreadAsync(package.DisposalToken);
                if (view == current)
                {
                    ShowAgentText();
                }
            }).FileAndForget("codebase/agent");
        }

        private void ShowAgentText()
        {
            AgentAnswer agent = current?.Search.Record?.Agent;
            bool open = ShowAgent.IsChecked == true && current?.Search.Record != null;
            AgentSummary.Text = agent?.Summary ?? "Агент...";
            ShowAgent.ToolTip = "Что получил бы агент на такой же вопрос" + (string.IsNullOrEmpty(agent?.Request) ? "" : ":\n" + agent.Request);
            Splitter.Visibility = open ? Visibility.Visible : Visibility.Collapsed;
            if (open && AgentRow.Height.Value == 0)
            {
                AgentRow.Height = new GridLength(1, GridUnitType.Star);
            }
            else if (!open)
            {
                AgentRow.Height = new GridLength(0);
            }
            string text = !open ? "" : agent == null ? "Спрашиваю..." : agent.Request == "" ? agent.Summary : agent.Request + "\n\n" + agent.Text;
            if (AgentText.Text != text)
            {
                AgentText.Text = text;
            }
        }

        private sealed class MarginConverter : IValueConverter
        {
            public object Convert(object value, Type targetType, object parameter, System.Globalization.CultureInfo culture) => new Thickness((double)value, 0, 0, 0);
            public object ConvertBack(object value, Type targetType, object parameter, System.Globalization.CultureInfo culture) => throw new NotSupportedException();
        }
    }
}
