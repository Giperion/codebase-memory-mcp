using System;
using Microsoft.VisualStudio;
using Microsoft.VisualStudio.Imaging;
using Microsoft.VisualStudio.Shell;
using Microsoft.VisualStudio.Shell.Interop;
using Task = System.Threading.Tasks.Task;

namespace CodeBase
{
    /// <summary>The bar with a message at the top of the main window.</summary>
    internal sealed class InfoBar : IVsInfoBarUIEvents
    {
        private readonly Action click;
        private uint cookie;

        private InfoBar(Action onClick)
        {
            click = onClick;
        }

        /// <summary>`action`: the text of a link, `onClick` what it does, on the UI thread.</summary>
        public static async Task ShowAsync(AsyncPackage package, string text, string action, Action onClick)
        {
            await package.JoinableTaskFactory.SwitchToMainThreadAsync(package.DisposalToken);
            var shell = await package.GetServiceAsync(typeof(SVsShell)) as IVsShell;
            var factory = await package.GetServiceAsync(typeof(SVsInfoBarUIFactory)) as IVsInfoBarUIFactory;
            await package.JoinableTaskFactory.SwitchToMainThreadAsync(package.DisposalToken);
            if (shell == null || factory == null
                || ErrorHandler.Failed(shell.GetProperty((int)__VSSPROPID7.VSSPROPID_MainWindowInfoBarHost, out object found))
                || !(found is IVsInfoBarHost host))
            {
                return;
            }
            var model = new InfoBarModel(new[] { new InfoBarTextSpan(text) },
                                         new[] { new InfoBarHyperlink(action) },
                                         KnownMonikers.StatusInformation);
            IVsInfoBarUIElement element = factory.CreateInfoBar(model);
            var bar = new InfoBar(onClick);
            element.Advise(bar, out bar.cookie);
            host.AddInfoBar(element);
        }

        void IVsInfoBarUIEvents.OnClosed(IVsInfoBarUIElement infoBarUIElement)
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            infoBarUIElement.Unadvise(cookie);
        }

        void IVsInfoBarUIEvents.OnActionItemClicked(IVsInfoBarUIElement infoBarUIElement, IVsInfoBarActionItem actionItem)
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            infoBarUIElement.Close();
            click();
        }
    }
}
