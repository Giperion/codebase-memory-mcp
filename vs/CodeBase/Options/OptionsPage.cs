using System;
using System.ComponentModel;
using System.Runtime.InteropServices;
using System.Windows;
using Microsoft.VisualStudio.Shell;

namespace CodeBase
{
    /// <summary>Tools > Options > CodeBase.</summary>
    [Guid(Ids.OptionsPage)]
    [ComVisible(true)]
    public sealed class OptionsPage : UIElementDialogPage
    {
        private OptionsControl control;

        public string ServerExe { get; set; } = "";
        public string CacheFolder { get; set; } = "";

        public string Root { get; set; } = "";
        public string Uproject { get; set; } = "";

        public string ThirdParty { get; set; } = "";

        /// <summary>DTE.Properties["CodeBase", "General"].</summary>
        public override object AutomationObject => new OptionsAutomation(this);

        protected override UIElement Child => control ?? (control = new OptionsControl());

        public override void LoadSettingsFromStorage()
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            Settings settings = CodeBasePackage.Instance?.Settings;
            if (settings == null)
            {
                return;
            }
            ServerExe = settings.ServerExe;
            CacheFolder = settings.CacheFolder;
            string path = CodeBasePackage.Instance.Workspace?.Solution;
            SolutionSettings solution = path != null ? settings.Load(path) : new SolutionSettings();
            Root = solution.Root;
            Uproject = solution.Uproject;
            ThirdParty = solution.ThirdParty;
        }

        public override void SaveSettingsToStorage()
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            CodeBasePackage package = CodeBasePackage.Instance;
            Settings settings = package?.Settings;
            if (settings == null)
            {
                return;
            }
            bool changed = ServerExe != settings.ServerExe || CacheFolder != settings.CacheFolder;
            settings.ServerExe = ServerExe;
            settings.CacheFolder = CacheFolder;
            bool index = false;
            Workspace workspace = package.Workspace;
            if (workspace?.Solution != null)
            {
                SolutionSettings old = settings.Load(workspace.Solution);
                var now = new SolutionSettings { Root = Clean(Root), Uproject = Clean(Uproject), ThirdParty = Clean(ThirdParty) };
                index = old.Uproject != now.Uproject || old.ThirdParty != now.ThirdParty;
                changed |= !old.IsSame(now);
                settings.Save(workspace.Solution, now);
            }
            if (changed && package.IsActive)
            {
                workspace?.Reopen(index);
            }
        }

        protected override void OnActivate(CancelEventArgs e)
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            base.OnActivate(e);
            LoadSettingsFromStorage();
            control?.Show(this, CodeBasePackage.Instance?.Workspace);
        }

        protected override void OnApply(PageApplyEventArgs e)
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            if (control != null && e.ApplyBehavior == ApplyKind.Apply)
            {
                control.Take(this);
            }
            base.OnApply(e);
        }

        private static string Clean(string text) => (text ?? "").Trim();
    }

#pragma warning disable VSTHRD010 // automation calls on the UI thread
    /// <summary>The options for scripts: a change is saved and takes effect at once, as after OK.</summary>
    [ComVisible(true)]
    public sealed class OptionsAutomation
    {
        private readonly OptionsPage page;

        internal OptionsAutomation(OptionsPage owner)
        {
            page = owner;
        }

        public string ServerExe
        {
            get => Get(() => page.ServerExe);
            set => Set(() => page.ServerExe = value);
        }

        public string CacheFolder
        {
            get => Get(() => page.CacheFolder);
            set => Set(() => page.CacheFolder = value);
        }

        public string Root
        {
            get => Get(() => page.Root);
            set => Set(() => page.Root = value);
        }

        public string Uproject
        {
            get => Get(() => page.Uproject);
            set => Set(() => page.Uproject = value);
        }

        public string ThirdParty
        {
            get => Get(() => page.ThirdParty);
            set => Set(() => page.ThirdParty = value);
        }

        private string Get(Func<string> value)
        {
            page.LoadSettingsFromStorage();
            return value();
        }

        private void Set(Action change)
        {
            page.LoadSettingsFromStorage();
            change();
            page.SaveSettingsToStorage();
        }
    }
}
#pragma warning restore VSTHRD010
