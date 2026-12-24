using System;
using System.Collections.Generic;
using System.Linq;

namespace CodeBase
{
    /// <summary>
    /// The text of a search field, read as the server reads it (docs/EDITOR.md): all words have to fit, "-word" excludes,
    /// ".word" and "word." want the start and the end of a name, a comma separates alternatives. Says which letters of a
    /// name fit, and filters lists that are known in full.
    /// </summary>
    internal sealed class SearchQuery
    {
        private static readonly int[] none = new int[0];
        private readonly List<List<Word>> choices = new List<List<Word>>();
        private readonly List<Word> unwanted = new List<Word>();
        private readonly bool abbreviations;

        public SearchQuery(string text, bool allowAbbreviations)
        {
            abbreviations = allowAbbreviations;
            foreach (string choice in text.Split(','))
            {
                var words = new List<Word>();
                foreach (string part in choice.Split(new[] { ' ', '\t', '"' }, StringSplitOptions.RemoveEmptyEntries))
                {
                    if (part.Length > 1 && part[0] == '-' && part[1] != '>')
                    {
                        unwanted.Add(new Word(part.Substring(1)));
                    }
                    else
                    {
                        words.Add(new Word(part));
                    }
                }
                if (words.Count > 0)
                {
                    choices.Add(words);
                }
            }
        }

        /// <summary>No word says what is wanted.</summary>
        public bool IsEmpty => choices.Count == 0;

        /// <summary>
        /// Which letters of a name fit, as pairs of start and length in ascending order. Of "UWorld::Tick" the part that belongs
        /// to a name is taken: the last one, or for a scope any.
        /// </summary>
        public int[] Marks(string name, bool isScope = false)
        {
            if (string.IsNullOrEmpty(name) || IsEmpty)
            {
                return none;
            }
            var letters = new bool[name.Length];
            foreach (Word word in choices.SelectMany(words => words))
            {
                foreach (string part in isScope ? word.Parts : word.Parts.Skip(word.Parts.Length - 1))
                {
                    Mark(name, part, word, letters);
                }
            }
            var marks = new List<int>();
            for (int i = 0; i < letters.Length; i++)
            {
                if (!letters[i])
                {
                    continue;
                }
                if (i > 0 && letters[i - 1])
                {
                    marks[marks.Count - 1]++;
                }
                else
                {
                    marks.Add(i);
                    marks.Add(1);
                }
            }
            return marks.ToArray();
        }

        /// <summary>
        /// How well a row fits: 0 is best, -1 not at all. A word may stand in the name, the scope or the rest, say the
        /// parameters; as an abbreviation only in the name.
        /// </summary>
        public int Match(string name, string scope, string rest)
        {
            string full = string.IsNullOrEmpty(scope) ? name : scope + "::" + name;
            if (unwanted.Any(word => word.Find(full) >= 0 || (word.AtStart && word.Find(name) >= 0)))
            {
                return -1;
            }
            int best = IsEmpty ? 0 : -1;
            foreach (List<Word> words in choices)
            {
                int sum = 0;
                foreach (Word word in words)
                {
                    int own = Match(word, name, full, rest);
                    if (own < 0)
                    {
                        sum = -1;
                        break;
                    }
                    sum += own;
                }
                if (sum >= 0 && (best < 0 || sum < best))
                {
                    best = sum;
                }
            }
            return best;
        }

        private int Match(Word word, string name, string full, string rest)
        {
            int at = word.Find(name);
            if (at >= 0)
            {
                return word.Text.Length == name.Length ? 0 : at == 0 ? 1 : StartsWord(name, at) ? 2 : 4;
            }
            if (word.Find(full) >= 0)
            {
                return 5;
            }
            if (!string.IsNullOrEmpty(rest) && !word.AtStart && !word.AtEnd && word.Find(rest) >= 0)
            {
                return 6;
            }
            return abbreviations && !word.AtStart && !word.AtEnd && Abbreviation(name, word.Text) != null ? 8 : -1;
        }

        private void Mark(string name, string part, Word word, bool[] letters)
        {
            int at = word.AtEnd ? name.Length - part.Length : BestPlace(name, part);
            if (at >= 0 && string.Compare(name, at, part, 0, part.Length, StringComparison.OrdinalIgnoreCase) == 0)
            {
                for (int i = 0; i < part.Length; i++)
                {
                    letters[at + i] = true;
                }
            }
            else if (abbreviations)
            {
                foreach (int i in Abbreviation(name, part) ?? none)
                {
                    letters[i] = true;
                }
            }
        }

        /// <summary>The first place at the start of a word, else the first one; -1 if there is none.</summary>
        private static int BestPlace(string name, string part)
        {
            int first = -1;
            for (int at = 0; (at = name.IndexOf(part, at, StringComparison.OrdinalIgnoreCase)) >= 0; at++)
            {
                if (StartsWord(name, at))
                {
                    return at;
                }
                first = first < 0 ? at : first;
            }
            return first;
        }

        /// <summary>
        /// "gtwrld" in "GetWorld": the letters in their order, the first one at the start of a word, and after a gap at the
        /// start of a later word or further on in the same one. Null if it does not fit.
        /// </summary>
        private static int[] Abbreviation(string name, string part)
        {
            if (part.Length == 0 || part.Length > name.Length || name.Length > 200)
            {
                return null;
            }
            var places = new int[part.Length];
            var failed = new bool[(part.Length + 1) * (name.Length + 1)];
            return Fit(0, 0) ? places : null;

            bool Fit(int letter, int from)
            {
                if (letter == part.Length)
                {
                    return true;
                }
                if (failed[letter * (name.Length + 1) + from])
                {
                    return false;
                }
                bool sameWord = letter > 0;
                for (int i = from; i < name.Length; i++)
                {
                    bool starts = StartsWord(name, i);
                    sameWord = sameWord && !starts;
                    if (char.ToLowerInvariant(name[i]) == char.ToLowerInvariant(part[letter]) && (starts || sameWord))
                    {
                        places[letter] = i;
                        if (Fit(letter + 1, i + 1))
                        {
                            return true;
                        }
                    }
                }
                failed[letter * (name.Length + 1) + from] = true;
                return false;
            }
        }

        private static bool StartsWord(string name, int at)
        {
            if (at == 0)
            {
                return true;
            }
            char here = name[at], before = name[at - 1];
            if (char.IsUpper(here))
            {
                return !char.IsUpper(before) || (at + 1 < name.Length && char.IsLower(name[at + 1]));
            }
            return char.IsLetter(here) ? !char.IsLetter(before) : char.IsDigit(here) && !char.IsDigit(before);
        }

        private sealed class Word
        {
            public Word(string text)
            {
                AtStart = text.Length > 1 && text[0] == '.';
                text = AtStart ? text.Substring(1) : text;
                AtEnd = text.Length > 1 && text[text.Length - 1] == '.';
                Text = AtEnd ? text.Substring(0, text.Length - 1) : text;
                Parts = Text.Split(new[] { "::", "/", "\\" }, StringSplitOptions.RemoveEmptyEntries);
                Parts = Parts.Length > 0 ? Parts : new[] { Text };
            }

            public string Text { get; }
            public string[] Parts { get; }
            public bool AtStart { get; }
            public bool AtEnd { get; }

            /// <summary>Where the word stands letter by letter, or -1.</summary>
            public int Find(string text)
            {
                if (AtEnd)
                {
                    bool ends = text.EndsWith(Text, StringComparison.OrdinalIgnoreCase)
                                && (!AtStart || text.StartsWith(Text, StringComparison.OrdinalIgnoreCase));
                    return ends ? text.Length - Text.Length : -1;
                }
                return AtStart ? (text.StartsWith(Text, StringComparison.OrdinalIgnoreCase) ? 0 : -1)
                               : text.IndexOf(Text, StringComparison.OrdinalIgnoreCase);
            }
        }
    }
}
