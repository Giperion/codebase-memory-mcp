using System;
using System.ComponentModel.Design;
using System.Runtime.InteropServices;
using System.Threading;
using Microsoft.VisualStudio;
using Microsoft.VisualStudio.Shell;
using Microsoft.VisualStudio.Shell.Interop;
using Task = System.Threading.Tasks.Task;

namespace CodeBase
{
    /// <summary>
    /// Loaded in the background after the start of Visual Studio. Does nothing but write to the log if the extension with
    /// the same keys is enabled; else shows the commands and opens the index of the solution.
    /// </summary>
    [PackageRegistration(UseManagedResourcesOnly = true, AllowsBackgroundLoading = true)]
    [InstalledProductRegistration("#110", "#112", "1.0")]
    [Guid(Ids.Package)]
    [ProvideMenuResource("Menus.ctmenu", 1)]
    [ProvideKeyBindingTable(Ids.GlobalKeysText, 114, AllowNavKeyBinding = true)]
    [ProvideKeyBindingTable(Ids.EditorKeysText, 115, AllowNavKeyBinding = true)]
    [ProvideAutoLoad(VSConstants.UICONTEXT.ShellInitialized_string, PackageAutoLoadFlags.BackgroundLoad)]
    [ProvideToolWindow(typeof(ReferencesWindow), Style = VsDockStyle.Tabbed, Orientation = ToolWindowOrientation.Bottom,
                       Window = ToolWindowGuids80.Outputwindow, Transient = true)]
    [ProvideOptionPage(typeof(OptionsPage), "CodeBase", "General", 110, 113, supportsAutomation: true)]
    public sealed class CodeBasePackage : AsyncPackage
    {
        private IVsShell shell;
        private UIContext context;
        private Keys keys;

        internal static CodeBasePackage Instance { get; private set; }

        internal Settings Settings { get; private set; }
        internal Workspace Workspace { get; private set; }
        internal Navigator Navigator { get; private set; }
        internal StatusBar StatusBar { get; private set; }

        /// <summary>The commands may work.</summary>
        internal bool IsActive => context != null && context.IsActive;

        internal static void ShowOptions() => Instance.ShowOptionPage(typeof(OptionsPage));

        /// <summary>Asked before every command, too: should the other extension ever be there without a restart, this one
        /// goes at once.</summary>
        internal bool StayAway()
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            if (!OtherAssistant.IsEnabled(shell))
            {
                return false;
            }
            if (IsActive)
            {
                context.IsActive = false; // hides the commands
                keys?.Dispose();
                Workspace.Dispose();
            }
            Log.WriteImportant(OtherAssistant.Message);
            return true;
        }

        protected override async Task InitializeAsync(CancellationToken cancellationToken, IProgress<ServiceProgressData> progress)
        {
            await JoinableTaskFactory.SwitchToMainThreadAsync(cancellationToken);
            Instance = this;
            Log.Start(this);
            Settings = new Settings(this);
            context = UIContext.FromUIContextGuid(Ids.Active);
            shell = await GetServiceAsync(typeof(SVsShell)) as IVsShell;
            var commands = await GetServiceAsync(typeof(IMenuCommandService)) as OleMenuCommandService;
            var filter = await GetServiceAsync(typeof(SVsFilterKeys)) as IVsFilterKeys2;
            var uiShell = await GetServiceAsync(typeof(SVsUIShell)) as IVsUIShell;
            await JoinableTaskFactory.SwitchToMainThreadAsync(cancellationToken);
            if (shell == null || StayAway() || commands == null || filter == null || uiShell == null)
            {
                return;
            }
            StatusBar = new StatusBar(this);
            Navigator = new Navigator(this);
            Workspace = new Workspace(this, Settings, StatusBar);
            new Commands(this).Register(commands);
            keys = new Keys(this, filter, uiShell);
            context.IsActive = true;
            await Workspace.StartAsync();
        }

        public override IVsAsyncToolWindowFactory GetAsyncToolWindowFactory(Guid toolWindowType)
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            return toolWindowType == typeof(ReferencesWindow).GUID ? this : base.GetAsyncToolWindowFactory(toolWindowType);
        }

        protected override System.Threading.Tasks.Task<object> InitializeToolWindowAsync(Type toolWindowType, int id, CancellationToken cancellationToken) =>
            Task.FromResult<object>(this); // what the window is made with

        protected override void Dispose(bool disposing)
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            if (disposing)
            {
                keys?.Dispose();
                Workspace?.Dispose();
            }
            base.Dispose(disposing);
        }
    }
}
