using Newtonsoft.Json.Linq;

namespace CodeBase
{
    /// <summary>What answers with a list have in common, in words for the user.</summary>
    internal static class Rows
    {
        /// <summary>The index or the list of files is still being brought up to date.</summary>
        public static bool IsPreliminary(JObject answer) => (bool?)answer["stale"] == true || (bool?)answer["partial"] == true;

        public static string Count(JObject answer, string list)
        {
            int shown = (answer[list] as JArray)?.Count ?? 0;
            string text = shown == 0 ? "Ничего не найдено" : shown < (int?)answer["total"] ? $"{shown} из {answer["total"]}" : shown.ToString();
            if ((bool?)answer["stale"] == true)
            {
                text += ", индекс обновляется";
            }
            if ((bool?)answer["partial"] == true)
            {
                text += ", список ещё не полон";
            }
            return (string)answer["outdated"] is string why ? text + ". Индекс устарел: " + why : text;
        }

        public static string WhyUnknown(JObject answer)
        {
            string word = (string)answer["word"];
            return string.IsNullOrEmpty(word) ? "здесь нет имени" : $"неизвестно, что значит {word}: {Why(answer)}";
        }

        public static string Why(JObject answer) => ServerText.Russian((string)answer["why"]) ?? "это не имя из C++";
    }
}
