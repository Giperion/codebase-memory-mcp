using System;
using System.ComponentModel.Design;
using System.Runtime.InteropServices;
using System.Threading;
using Microsoft.VisualStudio;
using Microsoft.VisualStudio.Shell;
using Microsoft.VisualStudio.Shell.Interop;
using Task = System.Threading.Tasks.Task;

namespace CodeBase.Tests
{
    /// <summary>
    /// Stands in for the extension whose keys CodeBase uses: the same package number and the same keys, so the guard and
    /// the fate of the keys can be tried without that extension, its settings and its licence. Its commands only write
    /// their name to the status bar.
    /// </summary>
    [PackageRegistration(UseManagedResourcesOnly = true, AllowsBackgroundLoading = true)]
    [Guid("44630d46-96b5-488c-8df9-26e21db8c1a3")]
    [ProvideMenuResource("Menus.ctmenu", 1)]
    [ProvideAutoLoad(VSConstants.UICONTEXT.ShellInitialized_string, PackageAutoLoadFlags.BackgroundLoad)]
    public sealed class StandInPackage : AsyncPackage
    {
        protected override async Task InitializeAsync(CancellationToken cancellationToken, IProgress<ServiceProgressData> progress)
        {
            await JoinableTaskFactory.SwitchToMainThreadAsync(cancellationToken);
            var commands = await GetServiceAsync(typeof(IMenuCommandService)) as OleMenuCommandService;
            var bar = await GetServiceAsync(typeof(SVsStatusbar)) as IVsStatusbar;
            await JoinableTaskFactory.SwitchToMainThreadAsync(cancellationToken);
            foreach (int id in new[] { 0x100, 0x101 })
            {
                commands?.AddCommand(new MenuCommand((s, e) =>
                {
                    ThreadHelper.ThrowIfNotOnUIThread();
                    bar?.SetText("StandIn " + id.ToString("x"));
                }, new CommandID(new Guid("44630d46-96b5-488c-8df9-26e21db8c1ff"), id)));
            }
        }
    }
}
