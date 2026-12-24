using System;
using System.Threading;
using System.Threading.Tasks;
using Microsoft.VisualStudio.Shell;
using Microsoft.VisualStudio.Shell.Interop;
using Microsoft.VisualStudio.Threading;
using Task = System.Threading.Tasks.Task;

namespace CodeBase
{
    /// <summary>The status bar of Visual Studio, from any thread.</summary>
    internal sealed class StatusBar
    {
        private readonly AsyncPackage package;

        public StatusBar(AsyncPackage owner)
        {
            package = owner;
        }

        public void Show(string text)
        {
            package.JoinableTaskFactory.RunAsync(() => ShowAsync(text)).FileAndForget("codebase/status");
        }

        private async Task ShowAsync(string text)
        {
            await package.JoinableTaskFactory.SwitchToMainThreadAsync(package.DisposalToken);
            Get()?.SetText(text);
        }

        /// <summary>Something is going on until the result is disposed.</summary>
        public async Task<IDisposable> StartAsync(CancellationToken cancel)
        {
            await package.JoinableTaskFactory.SwitchToMainThreadAsync(cancel);
            object icon = (short)Constants.SBAI_Find;
            Get()?.Animation(1, ref icon);
            await TaskScheduler.Default;
            return new Working(this);
        }

        private static IVsStatusbar Get()
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            return Package.GetGlobalService(typeof(SVsStatusbar)) as IVsStatusbar;
        }

        private async Task EndAsync()
        {
            await package.JoinableTaskFactory.SwitchToMainThreadAsync(package.DisposalToken);
            object icon = (short)Constants.SBAI_Find;
            Get()?.Animation(0, ref icon);
        }

        private sealed class Working : IDisposable
        {
            private readonly StatusBar bar;

            public Working(StatusBar owner)
            {
                bar = owner;
            }

            public void Dispose()
            {
                bar.package.JoinableTaskFactory.RunAsync(bar.EndAsync).FileAndForget("codebase/status");
            }
        }
    }
}
