using System;
using System.ComponentModel.Design;
using Microsoft.VisualStudio;
using Microsoft.VisualStudio.Shell;
using Microsoft.VisualStudio.Shell.Interop;
using Task = System.Threading.Tasks.Task;

namespace CodeBase
{
    /// <summary>What the commands of CodeBase.vsct do.</summary>
    internal sealed class Commands
    {
        private readonly CodeBasePackage package;

        public Commands(CodeBasePackage owner)
        {
            package = owner;
        }

        public void Register(OleMenuCommandService service)
        {
            var dialogs = new SearchDialogs(package);
            var jump = new GotoCommands(package);
            Add(service, Ids.FindSymbolDialog, dialogs.FindSymbolAsync);
            Add(service, Ids.OpenFileInSolutionDialog, dialogs.OpenFileAsync);
            Add(service, Ids.FindReferences, () => ReferencesCommands.FindAtCaretAsync(package));
            Add(service, Ids.ShowReferences, () => ReferencesCommands.ShowLastAsync(package));
            Add(service, Ids.CopyAnswer, () => ReferencesCommands.CopyAnswerAsync(package));
            Add(service, Ids.ReportAnswer, () => ReferencesCommands.ReportAsync(package));
            Add(service, Ids.ListMethodsInCurrentFile, dialogs.ListMethodsAsync);
            Add(service, Ids.GotoImplementation, jump.GotoImplementationAsync);
            Add(service, Ids.GotoRelated, jump.GotoRelatedAsync);
            Add(service, Ids.OpenCorrespondingFile, dialogs.OpenCorrespondingFileAsync);
            Add(service, Ids.NavigateBack, () => MoveAsync(-1, VSConstants.VSStd97CmdID.ShellNavBackward));
            Add(service, Ids.NavigateForward, () => MoveAsync(1, VSConstants.VSStd97CmdID.ShellNavForward));
            Add(service, Ids.RebuildIndex, RebuildIndexAsync);
            Add(service, Ids.ShowLog, Log.ShowAsync);
            Add(service, Ids.ShowOptions, ShowOptionsAsync);
        }

        /// <summary>`run` starts on the UI thread. What goes wrong is told in the status bar, never by a dialog.</summary>
        private void Add(OleMenuCommandService service, int id, Func<Task> run)
        {
            var command = new OleMenuCommand((s, e) => package.JoinableTaskFactory.RunAsync(() => RunAsync(run)).FileAndForget("codebase/command"),
                                             new CommandID(Ids.Commands, id));
            command.BeforeQueryStatus += (s, e) => command.Visible = command.Enabled = package.IsActive;
            service.AddCommand(command);
        }

        private async Task RunAsync(Func<Task> run)
        {
            await package.JoinableTaskFactory.SwitchToMainThreadAsync(package.DisposalToken);
            if (package.StayAway())
            {
                return;
            }
            try
            {
                await run();
            }
            catch (OperationCanceledException)
            {
            }
            catch (Exception e) when (e is NotReadyException || e is ServerGoneException || e is ServerErrorException)
            {
                Log.Write(e.Message);
                package.StatusBar.Show("CodeBase: " + e.Message);
            }
            catch (Exception e)
            {
                Log.Write("Команда не выполнена", e);
                package.StatusBar.Show("CodeBase: " + e.Message);
            }
        }

        private async Task MoveAsync(int step, VSConstants.VSStd97CmdID ofVisualStudio)
        {
            await package.JoinableTaskFactory.SwitchToMainThreadAsync(package.DisposalToken);
            if (!package.Navigator.Move(step) && await package.GetServiceAsync(typeof(SVsUIShell)) is IVsUIShell shell)
            {
                // No jump of ours: that of Visual Studio is better than a dead key.
                await package.JoinableTaskFactory.SwitchToMainThreadAsync(package.DisposalToken);
                Guid group = VSConstants.GUID_VSStandardCommandSet97;
                object none = null;
                shell.PostExecCommand(ref group, (uint)ofVisualStudio, 0, ref none);
            }
        }

        private async Task RebuildIndexAsync()
        {
            await package.JoinableTaskFactory.SwitchToMainThreadAsync(package.DisposalToken);
            if (package.Workspace.Solution == null)
            {
                throw new NotReadyException(package.Workspace.NotReady);
            }
            package.Workspace.Reopen(index: true);
        }

        private async Task ShowOptionsAsync()
        {
            await package.JoinableTaskFactory.SwitchToMainThreadAsync(package.DisposalToken);
            CodeBasePackage.ShowOptions();
        }
    }
}
