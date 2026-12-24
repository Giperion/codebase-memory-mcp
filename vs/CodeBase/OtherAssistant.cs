using System;
using Microsoft.VisualStudio;
using Microsoft.VisualStudio.Shell;
using Microsoft.VisualStudio.Shell.Interop;

namespace CodeBase
{
    /// <summary>
    /// The extension whose keys this one uses. The two must not work at the same time: whoever has it enabled wants to
    /// use it.
    ///
    /// "Enabled" is what Visual Studio says: an extension that is switched off in "Manage Extensions" is not registered,
    /// so its package does not exist for this process. That is known at the start, before anything of the other extension
    /// has run, and cannot change without a restart. The switch in its own menu does not count: its commands keep their
    /// keys even when it is off.
    /// </summary>
    internal static class OtherAssistant
    {
        public const string Message =
            "Visual Assist включен, чтобы воспользоваться этим расширением отключите Visual Assist";

        private static Guid package = new Guid("44630d46-96b5-488c-8df9-26e21db8c1a3");

        public static bool IsEnabled(IVsShell shell)
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            return ErrorHandler.Succeeded(shell.IsPackageInstalled(ref package, out int installed)) && installed != 0;
        }
    }
}
