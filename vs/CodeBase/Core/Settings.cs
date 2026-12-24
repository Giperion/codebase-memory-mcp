using System;
using System.IO;
using System.Security.Cryptography;
using System.Text;
using Microsoft.VisualStudio.Settings;
using Microsoft.VisualStudio.Shell;
using Microsoft.VisualStudio.Shell.Settings;

namespace CodeBase
{
    /// <summary>
    /// What the options page shows. Server and cache folder hold for all solutions, the rest for one each. An empty text
    /// means the default. Kept in the settings store of this Visual Studio; on the UI thread.
    /// </summary>
    internal sealed class Settings
    {
        private const string General = "CodeBase";
        private const string Windows = "CodeBase\\Windows";
        private const string Solutions = "CodeBase\\Solutions\\";
        private readonly WritableSettingsStore store;

        public Settings(IServiceProvider services)
        {
            ThreadHelper.ThrowIfNotOnUIThread();
            store = new ShellSettingsManager(services).GetWritableSettingsStore(SettingsScope.UserSettings);
        }

        public string ServerExe
        {
            get => Get(General, nameof(ServerExe));
            set => Set(General, nameof(ServerExe), value);
        }

        public string CacheFolder
        {
            get => Get(General, nameof(CacheFolder));
            set => Set(General, nameof(CacheFolder), value);
        }

        /// <summary>What the windows remember by themselves: sizes, switches. "" if it is not known.</summary>
        public string Recall(string name) => Get(Windows, name);

        public void Remember(string name, string value) => Set(Windows, name, value);

        public SolutionSettings Load(string solution) => new SolutionSettings
        {
            Root = Get(Key(solution), nameof(SolutionSettings.Root)),
            Uproject = Get(Key(solution), nameof(SolutionSettings.Uproject)),
            ThirdParty = Get(Key(solution), nameof(SolutionSettings.ThirdParty)),
        };

        public void Save(string solution, SolutionSettings settings)
        {
            string key = Key(solution);
            Set(key, "Path", solution);
            Set(key, nameof(SolutionSettings.Root), settings.Root);
            Set(key, nameof(SolutionSettings.Uproject), settings.Uproject);
            Set(key, nameof(SolutionSettings.ThirdParty), settings.ThirdParty);
        }

        /// <summary>The server that came with the extension.</summary>
        public static string DefaultServerExe =>
            Path.Combine(Path.GetDirectoryName(typeof(Settings).Assembly.Location), "server", "codebase-memory-mcp.exe");

        /// <summary>
        /// On the drive of the sources: the index of Unreal Engine has more than a gigabyte, and the drive of Windows often
        /// has no room for it. For sources on another computer the local drive with the most room is taken, any but that
        /// of Windows if there is one. Slow drives may be asked: not on the UI thread.
        /// </summary>
        public static string DefaultCacheFolder(string root)
        {
            string drive = Path.GetPathRoot(Path.GetFullPath(root));
            if (drive.StartsWith(@"\\") || new DriveInfo(drive).DriveType == DriveType.Network)
            {
                string windows = Path.GetPathRoot(Environment.SystemDirectory);
                DriveInfo best = null;
                foreach (DriveInfo one in DriveInfo.GetDrives())
                {
                    if (one.DriveType != DriveType.Fixed || !one.IsReady)
                    {
                        continue;
                    }
                    bool oneIsWindows = Same(one.Name, windows);
                    bool bestIsWindows = best != null && Same(best.Name, windows);
                    if (best == null || (bestIsWindows && !oneIsWindows)
                        || (bestIsWindows == oneIsWindows && one.AvailableFreeSpace > best.AvailableFreeSpace))
                    {
                        best = one;
                    }
                }
                drive = best?.Name ?? windows;
            }
            return Path.Combine(drive, "CodeBaseCache");
        }

        private static bool Same(string a, string b) => string.Equals(a, b, StringComparison.OrdinalIgnoreCase);

        /// <summary>A path is no good name for a collection, because of its backslashes.</summary>
        private static string Key(string solution)
        {
            using (var hash = SHA256.Create())
            {
                byte[] bytes = hash.ComputeHash(Encoding.UTF8.GetBytes(solution.ToUpperInvariant()));
                return Solutions + BitConverter.ToString(bytes, 0, 8).Replace("-", "");
            }
        }

        private string Get(string collection, string name) => store.GetString(collection, name, "");

        private void Set(string collection, string name, string value)
        {
            store.CreateCollection(collection);
            store.SetString(collection, name, (value ?? "").Trim());
        }
    }

    internal sealed class SolutionSettings
    {
        public string Root { get; set; } = "";
        public string Uproject { get; set; } = "";
        public string ThirdParty { get; set; } = ""; // used, all, none; empty: what the server takes

        public bool IsSame(SolutionSettings other) =>
            Root == other.Root && Uproject == other.Uproject && ThirdParty == other.ThirdParty;
    }
}
