using System.Linq;
using System.Windows;
using System.Windows.Controls;
using Microsoft.Win32;

namespace CodeBase
{
    /// <summary>The fields of the options page. An empty field means the default, which the hint below it names.</summary>
    public partial class OptionsControl : UserControl
    {
        public OptionsControl()
        {
            InitializeComponent();
        }

        internal void Show(OptionsPage page, Workspace workspace)
        {
            Server.Text = page.ServerExe;
            Cache.Text = page.CacheFolder;
            Root.Text = page.Root;
            Uproject.Text = page.Uproject;
            ThirdParty.SelectedItem = ThirdParty.Items.Cast<ComboBoxItem>().FirstOrDefault(i => (string)i.Tag == page.ThirdParty)
                                      ?? ThirdParty.Items[0];
            ServerHint.Text = "Пусто: сервер из расширения, " + Settings.DefaultServerExe;
            CacheHint.Text = "Пусто: папка CodeBaseCache на диске исходников. Для Unreal Engine нужно около 1,5 ГБ.";
            SolutionBox.IsEnabled = workspace?.Solution != null;
            SolutionPath.Text = workspace?.Solution ?? "Решение не открыто";
            SolutionPath.ToolTip = workspace?.Solution;
            RootHint.Text = "Пусто: корень Unreal Engine, внутри которого лежит решение, а если его нет, папка решения."
                            + (workspace?.Root != null ? " Сейчас: " + workspace.Root : "");
        }

        internal void Take(OptionsPage page)
        {
            page.ServerExe = Server.Text.Trim();
            page.CacheFolder = Cache.Text.Trim();
            page.Root = Root.Text.Trim();
            page.Uproject = Uproject.Text.Trim();
            page.ThirdParty = (string)((ComboBoxItem)ThirdParty.SelectedItem)?.Tag ?? "";
        }

        private void ChooseServer(object sender, RoutedEventArgs e) => ChooseFile(Server, "codebase-memory-mcp.exe|*.exe");

        private void ChooseUproject(object sender, RoutedEventArgs e) => ChooseFile(Uproject, "Unreal Engine (*.uproject)|*.uproject");

        private void ChooseCache(object sender, RoutedEventArgs e) => ChooseFolder(Cache);

        private void ChooseRoot(object sender, RoutedEventArgs e) => ChooseFolder(Root);

        private void ChooseFile(TextBox target, string filter)
        {
            var dialog = new OpenFileDialog { Filter = filter, FileName = target.Text };
            if (dialog.ShowDialog(Window.GetWindow(this)) == true)
            {
                target.Text = dialog.FileName;
            }
        }

        private static void ChooseFolder(TextBox target)
        {
            using (var dialog = new System.Windows.Forms.FolderBrowserDialog { SelectedPath = target.Text })
            {
                if (dialog.ShowDialog() == System.Windows.Forms.DialogResult.OK)
                {
                    target.Text = dialog.SelectedPath;
                }
            }
        }
    }
}
