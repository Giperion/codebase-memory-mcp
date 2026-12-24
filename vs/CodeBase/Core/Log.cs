using System;
using System.Collections.Concurrent;
using System.Text;
using System.Threading;
using System.Threading.Tasks;
using Microsoft.VisualStudio.Shell;
using Microsoft.VisualStudio.Shell.Interop;
using Task = System.Threading.Tasks.Task;

namespace CodeBase
{
    /// <summary>The pane "CodeBase" of the Output window. Any thread may write; the lines get there in their order.</summary>
    internal static class Log
    {
        private const int MostWaiting = 10000;
        private static readonly ConcurrentQueue<string> waiting = new ConcurrentQueue<string>();
        private static int flushing;
        private static AsyncPackage package;
        private static IVsOutputWindowPane pane;

        public static void Start(AsyncPackage owner)
        {
            package = owner;
            Flush();
        }

        public static void Write(string text)
        {
            if (waiting.Count < MostWaiting)
            {
                waiting.Enqueue(DateTime.Now.ToString("HH:mm:ss.fff ") + text + "\r\n");
            }
            Flush();
        }

        public static void Write(string what, Exception e) => Write(what + ": " + e.Message + "\r\n" + e);

        /// <summary>Also to ActivityLog.xml, for what is looked for when the extension does not do anything.</summary>
        public static void WriteImportant(string text)
        {
            Write(text);
            ActivityLog.TryLogWarning("CodeBase", text);
        }

        public static async Task ShowAsync()
        {
            await package.JoinableTaskFactory.SwitchToMainThreadAsync(package.DisposalToken);
            CreatePane();
            pane?.Activate();
            var shell = await package.GetServiceAsync(typeof(SVsUIShell)) as IVsUIShell;
            await package.JoinableTaskFactory.SwitchToMainThreadAsync(package.DisposalToken);
            Guid output = new Guid(ToolWindowGuids80.Outputwindow);
            if (shell != null && shell.FindToolWindow((uint)__VSFINDTOOLWIN.FTW_fForceCreate, ref output, out var frame) == 0)
            {
                frame?.Show();
            }
        }

        private static void Flush()
        {
            // Not when Visual Studio ends: it waits for all that was started here.
            if (package == null || package.DisposalToken.IsCancellationRequested || waiting.IsEmpty || Interlocked.Exchange(ref flushing, 1) != 0)
            {
                return;
            }
            package.JoinableTaskFactory.RunAsync(FlushAsync).FileAndForget("codebase/log");
        }

        private static async Task FlushAsync()
        {
            try
            {
                await Task.Delay(50).ConfigureAwait(false); // many lines at once
                await package.JoinableTaskFactory.SwitchToMainThreadAsync(package.DisposalToken);
                CreatePane();
                var text = new StringBuilder();
                while (waiting.TryDequeue(out string line))
                {
                    text.Append(line);
                }
                pane?.OutputStringThreadSafe(text.ToString());
            }
            catch (OperationCanceledException)
            {
                // Visual Studio ends.
            }
            finally
            {
                Volatile.Write(ref flushing, 0);
            }
            Flush();
        }

        private static void CreatePane()
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            if (pane == null && Package.GetGlobalService(typeof(SVsOutputWindow)) is IVsOutputWindow window)
            {
                Guid id = Ids.LogPane;
                window.CreatePane(ref id, "CodeBase", fInitVisible: 1, fClearWithSolution: 0);
                window.GetPane(ref id, out pane);
            }
        }
    }
}
