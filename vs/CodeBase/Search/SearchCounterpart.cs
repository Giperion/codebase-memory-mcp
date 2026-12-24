using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Threading;
using System.Threading.Tasks;
using Newtonsoft.Json.Linq;
using Task = System.Threading.Tasks.Task;

namespace CodeBase
{
    /// <summary>The header of a source and the source of a header.</summary>
    internal static class SearchCounterpart
    {
        private static readonly string[] headers = { ".h", ".hpp", ".hh", ".hxx", ".inl", ".ipp" };
        private static readonly string[] sources = { ".cpp", ".c", ".cc", ".cxx", ".m", ".mm" };

        /// <summary>
        /// Full paths, the best first. What the server does not know, a file outside of the root or a new one, is looked for in
        /// its own folder.
        /// </summary>
        public static async Task<IReadOnlyList<string>> FindAsync(Workspace workspace, string path, CancellationToken cancel)
        {
            var found = new List<string>();
            Exception problem = null;
            try
            {
                JObject answer = await workspace.AskAsync("editor/counterpart", new { path, wait = false }, cancel).ConfigureAwait(false);
                found.AddRange((answer["files"] ?? new JArray()).Select(file => workspace.FullPath((string)file["path"])));
            }
            catch (Exception e) when (e is NotReadyException || e is ServerGoneException || e is ServerErrorException)
            {
                problem = e;
            }
            if (found.Count == 0)
            {
                found.AddRange(await Task.Run(() => Beside(path), cancel).ConfigureAwait(false));
            }
            return found.Count == 0 && problem != null ? throw problem : found;
        }

        public static bool IsHeader(string path) => headers.Contains(Path.GetExtension(path).ToLowerInvariant());

        public static bool IsSource(string path) => sources.Contains(Path.GetExtension(path).ToLowerInvariant());

        private static IEnumerable<string> Beside(string path)
        {
            string[] others = IsHeader(path) ? sources : IsSource(path) ? headers : new string[0];
            string start = Path.Combine(Path.GetDirectoryName(path) ?? "", Path.GetFileNameWithoutExtension(path));
            return others.Select(extension => start + extension).Where(File.Exists).ToArray();
        }
    }
}
