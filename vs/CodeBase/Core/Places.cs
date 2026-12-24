using System;
using System.IO;
using System.Linq;

namespace CodeBase
{
    /// <summary>A place in a file. Line and column count from 1; column 0: not known.</summary>
    internal sealed class Place
    {
        public Place(string path, int line, int column = 0)
        {
            Path = path;
            Line = line;
            Column = column;
        }

        public string Path { get; }
        public int Line { get; }
        public int Column { get; }

        public bool SameLine(Place other) =>
            other != null && Line == other.Line && string.Equals(Path, other.Path, StringComparison.OrdinalIgnoreCase);

        public override string ToString() => $"{Path}({Line},{Column})";
    }

    /// <summary>Where the sources of a solution are. Reads folders: not on the UI thread.</summary>
    internal static class SourceTree
    {
        private const int MostFoldersUp = 8;

        /// <summary>
        /// The folder to index for a solution: that of the engine if the solution belongs to one in source form (the
        /// solution of a game inside of it, too), else the folder of the solution.
        /// </summary>
        public static string FindRoot(string solutionFolder)
        {
            var folder = new DirectoryInfo(solutionFolder);
            for (int i = 0; i < MostFoldersUp && folder != null; i++, folder = folder.Parent)
            {
                if (File.Exists(Path.Combine(folder.FullName, @"Engine\Build\Build.version"))
                    && Directory.Exists(Path.Combine(folder.FullName, @"Engine\Source")))
                {
                    return folder.FullName;
                }
            }
            return solutionFolder;
        }

        /// <summary>
        /// The game project of a solution, or null if that is not clear; then the server decides. `names`: of the
        /// solution and its startup project.
        /// </summary>
        public static string FindUproject(string solutionFolder, string root, params string[] names)
        {
            string[] here = Files(solutionFolder);
            if (here.Length == 1)
            {
                return here[0];
            }
            string[] below = Directory.EnumerateDirectories(root).SelectMany(Files).ToArray();
            if (below.Length == 1)
            {
                return below[0];
            }
            foreach (string name in names.Where(n => !string.IsNullOrEmpty(n)))
            {
                string[] fit = here.Concat(below)
                                   .Where(f => string.Equals(Path.GetFileNameWithoutExtension(f), name,
                                                             StringComparison.OrdinalIgnoreCase))
                                   .Distinct(StringComparer.OrdinalIgnoreCase)
                                   .ToArray();
                if (fit.Length == 1)
                {
                    return fit[0];
                }
            }
            return null;
        }

        private static string[] Files(string folder)
        {
            try
            {
                return Directory.GetFiles(folder, "*.uproject");
            }
            catch (Exception e) when (e is IOException || e is UnauthorizedAccessException)
            {
                return new string[0];
            }
        }
    }
}
