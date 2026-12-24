using System;
using Newtonsoft.Json.Linq;

namespace CodeBase
{
    internal enum Certainty
    {
        Declaration, // of the symbol itself, not a use
        Exact,
        ThroughBase,
        Likely,
        Unresolved,
    }

    /// <summary>One place in an answer. Never changes but for `IsHidden`.</summary>
    internal sealed class ReferencePlace
    {
        /// <summary>As the server gives it: relative to the root, with '/'.</summary>
        public string Path { get; private set; }
        public int Line { get; private set; }
        public int Column { get; private set; }
        public int Length { get; private set; }
        public string Code { get; private set; }

        /// <summary>Where the name starts in `Code`; -1 if that is not known.</summary>
        public int NameStart { get; private set; }

        /// <summary>The function, class or variable around it; null at file level.</summary>
        public string In { get; private set; }
        public string Use { get; private set; }
        public bool IsWrite { get; private set; }
        public Certainty Certainty { get; private set; }

        /// <summary>Why it is unresolved, for the user.</summary>
        public string Reason { get; private set; }

        /// <summary>What the place calls, or null.</summary>
        public Callee To { get; private set; }

        /// <summary>The user took it out of the list.</summary>
        public bool IsHidden { get; set; }

        public static ReferencePlace Read(JToken place, string path)
        {
            var one = new ReferencePlace
            {
                Path = path,
                Line = (int)place["line"],
                Column = (int?)place["column"] ?? 0,
                Length = (int?)place["length"] ?? 0,
                Code = (string)place["code"],
                In = (string)place["in"],
                Use = (string)place["use"],
                IsWrite = (bool?)place["write"] == true,
                Certainty = CertaintyOf((string)place["certainty"]),
                Reason = ServerText.Russian((string)place["reason"]),
            };
            one.SetName((int?)place["code_column"]);
            if (place["to"] is JObject to)
            {
                string scope = (string)to["scope"];
                one.To = new Callee
                {
                    Name = (string.IsNullOrEmpty(scope) ? "" : scope + "::") + (string)to["name"],
                    Kind = (string)to["kind"],
                    Path = (string)to["path"],
                    Line = (int?)to["line"] ?? 1,
                };
            }
            return one;
        }

        /// <summary>One of the definitions and declarations of editor/goto.</summary>
        public static ReferencePlace ReadDeclaration(JToken symbol, bool defines)
        {
            var one = new ReferencePlace
            {
                Path = (string)symbol["path"],
                Line = (int)symbol["line"],
                Column = (int?)symbol["column"] ?? 0,
                Length = (int?)symbol["length"] ?? 0,
                Code = (string)symbol["code"] ?? (string)symbol["name"],
                In = (string)symbol["scope"],
                Use = defines ? "definition" : "declaration",
                Certainty = Certainty.Declaration,
            };
            one.SetName((int?)symbol["code_column"]);
            return one;
        }

        private void SetName(int? codeColumn)
        {
            int start = codeColumn != null && Column > 0 ? Column - codeColumn.Value : -1;
            NameStart = Code != null && start >= 0 && start + Length <= Code.Length ? start : -1;
        }

        private static Certainty CertaintyOf(string text)
        {
            switch (text)
            {
            case "through_base": return Certainty.ThroughBase;
            case "likely": return Certainty.Likely;
            case "unresolved": return Certainty.Unresolved;
            default: return Certainty.Exact;
            }
        }

        internal sealed class Callee
        {
            public string Name { get; set; }
            public string Kind { get; set; }
            public string Path { get; set; }
            public int Line { get; set; }
        }
    }
}
