using System;
using System.Collections.Generic;
using Microsoft.VisualStudio.Imaging;
using Microsoft.VisualStudio.Imaging.Interop;

namespace CodeBase
{
    /// <summary>The text of one column of a row.</summary>
    internal sealed class SearchCell
    {
        private static readonly int[] none = new int[0];

        public SearchCell(string text, int[] marks = null, int paleBefore = 0, int paleFrom = int.MaxValue)
        {
            Text = text ?? "";
            Marks = marks ?? none;
            PaleBefore = Math.Min(paleBefore, Text.Length);
            PaleFrom = Math.Min(paleFrom, Text.Length);
        }

        public string Text { get; }

        /// <summary>The letters that fit the query, as pairs of start and length.</summary>
        public int[] Marks { get; }

        /// <summary>What is before the one and from the other on is paler.</summary>
        public int PaleBefore { get; }
        public int PaleFrom { get; }

        public static int[] Shift(int[] marks, int by)
        {
            for (int i = 0; i < marks.Length; i += 2)
            {
                marks[i] += by;
            }
            return marks;
        }
    }

    /// <summary>One row of a list. Never changes, so that lists can be made in the background.</summary>
    internal sealed class SearchItem
    {
        public ImageMoniker Icon { get; set; }
        public SearchCell[] Cells { get; set; }
        public Place Target { get; set; }

        /// <summary>The name in the source, for the preview.</summary>
        public string Name { get; set; }

        /// <summary>Shown when the mouse rests on the row.</summary>
        public string Tip { get; set; }

        public bool IsSame(SearchItem other) =>
            other != null && Target.Line == other.Target.Line && Name == other.Name
            && string.Equals(Target.Path, other.Target.Path, StringComparison.OrdinalIgnoreCase);

        /// <summary>What a screen reader says.</summary>
        public override string ToString() => string.Join(", ", Array.ConvertAll(Cells, cell => cell.Text));

        public static ImageMoniker IconOf(string kind, bool isHidden)
        {
            if (isHidden)
            {
                switch (kind)
                {
                case "method": return KnownMonikers.MethodPrivate;
                case "field": return KnownMonikers.FieldPrivate;
                }
            }
            return Icons.OfKind(kind);
        }
    }

    /// <summary>What was found for a text.</summary>
    internal sealed class SearchAnswer
    {
        public IReadOnlyList<SearchItem> Items { get; set; } = new SearchItem[0];

        /// <summary>The line below the list.</summary>
        public string Status { get; set; } = "";

        /// <summary>There are more than Items.</summary>
        public bool HasMore { get; set; }

        /// <summary>The index was not up to date: the window asks again.</summary>
        public bool IsPreliminary { get; set; }

        /// <summary>Which row is selected first.</summary>
        public int Selected { get; set; }
    }
}
