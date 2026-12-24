using System;
using System.Collections.Generic;
using System.Linq;
using System.Text.RegularExpressions;
using Newtonsoft.Json.Linq;

namespace CodeBase
{
    /// <summary>
    /// What the server says in English, short and in Russian. The texts are those of src/refs/refs.cpp, refs_types.cpp,
    /// refs_place.cpp and src/mcp/editor.c. A text that is not known here is shown as it came: better than to hide it.
    /// </summary>
    internal static class ServerText
    {
        private static readonly KeyValuePair<Regex, string>[] texts = new[]
        {
            // Why a name or a place is not resolved.
            Text("depends on a template parameter", "зависит от параметра шаблона"),
            Text("(a )?type outside of the index", "тип не из индекса"),
            Text("object not found|an object that was not found", "объект не найден"),
            Text("(the )?class has no such member", "в классе нет такого члена"),
            Text("result type unknown|the result type of a call is unknown", "неизвестен тип результата вызова"),
            Text("expression not understood|an expression that is not understood", "выражение не разобрано"),
            Text("several candidates", "несколько кандидатов"),
            Text("nothing of this name is visible", "отсюда не видно ничего с таким именем"),
            Text("too much work|given up: too much work", "слишком долгий разбор"),
            Text("unbalanced preprocessor branch|a preprocessor branch with unbalanced brackets", "ветка #if с непарными скобками"),
            Text("source has changed|the source has changed since it was indexed", "файл изменился после индексации"),
            Text("the text is too large", "файл слишком большой"),
            Text("this file is no C or C\\+\\+", "это не файл C или C++"),
            Text("the file cannot be read as C or C\\+\\+", "файл не читается как C или C++"),
            Text("the file is not in the index", "файла нет в индексе"),
            Text("the build defines this macro", "макрос определяет сборка"),
            Text("a macro makes a string of it", "макрос делает из него строку"),
            Text("a word for the header tool or an attribute", "слово для UnrealHeaderTool или атрибут"),
            Text("a local name, or a template parameter", "локальное имя или параметр шаблона"),
            Text("it stands in a comment, a text, or a branch of the preprocessor that is switched off",
                 "стоит в комментарии, строке или выключенной ветке #if"),
            // What an answer may lack.
            Text("another class of this name has no such operator in the sources: a macro may write it",
                 "у другого класса с этим именем оператор может создавать макрос"),
            Text("the language has a word of this name: where the macro is meant instead is not looked for",
                 "это и слово языка: места, где имелся в виду макрос, не искались"),
            Text("operator signs in the bodies of macros are not looked at", "знаки операторов внутри макросов не просмотрены"),
            Text("implicit conversions are not found", "неявные преобразования не находятся"),
            Text("constructors that run where neither the type nor the member is named .*",
                 "не находятся конструкторы, которые вызываются без имени типа: неявные преобразования, копии, члены и базы вне списка "
                 + "инициализации, создание через StaticClass()"),
            Text("destructors run mostly without being named, such places are not found", "деструкторы вызываются неявно, такие места не находятся"),
            Text("destructors, and constructors that run where neither the type nor the member is named, are not listed",
                 "деструкторы и неявные конструкторы не показаны"),
            Text("values that a list gives it by its position, as in T\\{1, 2\\}, are only found by relation=writes",
                 "значения из списков вида T{1, 2} показывает только «Где меняется»"),
            Text("a list as \\{1, 2\\} may give it its value: .*", "значение может задавать список вида {1, 2}: место поля в классе не выяснено"),
            Text("(\\d+) lists as \\{1, 2\\} may give it a value by its position: .*", "списков вида {1, 2}, которые могут его задавать: $1"),
            Text("(\\d+) files have too many names and are not fully indexed", "не полностью проиндексировано файлов: $1"),
            Text("(about )?(\\d+) places were given up: too much work", "мест, на которые не хватило времени: $2"),
            Text("(about )?(\\d+) places with this operator sign have operands of unknown type", "мест с этим оператором и неизвестными типами: $2"),
            Text("(\\d+) places are in files that have changed since they were indexed", "мест в файлах, которые изменились после индексации: $1"),
            Text("too many classes to look for the other names that third-party code gives them", "псевдонимы классов в стороннем коде не искались"),
            Text("(\\d+) aliases may be other names of the class: too much work", "непроверенных псевдонимов класса: $1"),
            Text("(about )?(\\d+) places of .* may call it, too: their class could not be worked out",
                 "мест вроде NewObject<T>() с невыясненным классом: $2"),
            Text("(about )?(\\d+) more places? makes? an object of the class, and which constructor runs there is not known: ask for the class",
                 "ещё мест, где создаётся объект, но конструктор не выяснен: $2 (спросите о классе)"),
            Text("(about )?(\\d+) places hand the class to a function template that may make an object of it.*",
                 "мест вида x.Add<T>(), где объект может создавать шаблон: $2"),
            Text("the base classes of some classes could not be worked out: too much work", "у части классов не выяснены базовые классы"),
            Text("stopped before the end: the time is up, or it was cancelled", "поиск прерван: вышло время"),
            Text("stopped before the end: it took too much memory", "поиск прерван: не хватило памяти"),
            Text("(\\d+) class(es)? with such a function ha(s|ve) a base class that is not in the index, and may override it, too",
                 "классов, базы которых нет в индексе и которые тоже могут её переопределять: $1"),
            Text("classes that name the base class by an alias are not found", "классы, которые называют базу через псевдоним, не находятся"),
            // Errors.
            Text("the scanner broke down on this file", "разбор этого файла не удался"),
            Text("some source broke the resolver; asking again starts it anew|out of memory, or some source broke the resolver; asking again starts it anew",
                 "сервер не справился с этим местом; повторите вопрос"),
            Text("cannot be read", "файл не читается"),
        };

        private static readonly Regex writes = new Regex(
            "^((?<handed>\\d+) places hand it to a reference, a pointer or a function that may change it)?(, )?"
            + "((?<inside>\\d+) change a member of it or call a function that may)?( \\(relation=uses lists them among all others\\); )?not found: a copy of the whole object, [^;]*");

        public static string Russian(string text)
        {
            if (string.IsNullOrEmpty(text))
            {
                return text;
            }
            Match match = writes.Match(text);
            if (match.Success)
            {
                string handed = match.Groups["handed"].Value, inside = match.Groups["inside"].Value;
                return (handed != "" ? $"передаётся туда, где может измениться: {handed}; " : "")
                       + (inside != "" ? $"меняется член или вызывается не-const функция: {inside}; " : "")
                       + "не видны копирование объекта целиком, загрузка и репликация";
            }
            foreach (KeyValuePair<Regex, string> one in texts)
            {
                match = one.Key.Match(text);
                if (match.Success)
                {
                    return match.Result(one.Value);
                }
            }
            return text;
        }

        /// <summary>The parts of "incomplete", which are joined with "; ".</summary>
        public static IEnumerable<string> Parts(string incomplete)
        {
            string rest = incomplete ?? "";
            while (rest != "")
            {
                Match own = writes.Match(rest); // has a "; " in it
                int at = rest.IndexOf("; ", own.Success ? own.Length : 0, StringComparison.Ordinal);
                yield return Russian(at < 0 ? rest : rest.Substring(0, at));
                rest = at < 0 ? "" : rest.Substring(at + 2);
            }
        }

        /// <summary>What an answer of editor/references does not show, for the user; each a short sentence.</summary>
        public static List<string> Notes(JObject answer)
        {
            var notes = new List<string>();
            if ((string)answer["outdated"] is string outdated)
            {
                notes.Add("Индекс устарел: " + Russian(outdated));
            }
            // As the tool for agents says it, see cbm_refs_add_blind_spots() in mcp_refs_head.c.
            string relation = (string)answer["relation"];
            if ((relation == "uses" || relation == "callers") && (string)answer["means"] != "local")
            {
                bool reflected = (answer["symbol"]?["flags"] ?? new JArray()).Any(f => (string)f == "reflected");
                if ((int?)answer["total"] == 0)
                {
                    notes.Add("Здесь не видны: Blueprint и другие ассеты, вызовы по имени, сгенерированный код, C#, неиспользуемые плагины");
                }
                else if (reflected)
                {
                    notes.Add("Отмечено для Unreal: могут использовать и Blueprint, ассеты, вызовы по имени");
                }
            }
            string[] missing = Parts((string)answer["incomplete"]).ToArray();
            if (missing.Length > 0)
            {
                notes.Add("Может быть неполно: " + string.Join("; ", missing));
            }
            if (answer["reasons"] is JArray reasons && reasons.Count > 0)
            {
                notes.Add("Почему неясно: " + string.Join("; ", reasons.Select(r => $"{Russian((string)r["reason"])}: {r["places"]:N0}")));
            }
            var other = new List<string>();
            JToken not = answer["not_it"];
            Add(other, "другие символы", not?["symbols"]);
            Add(other, "локальные имена", not?["locals"]);
            Add(other, "слова в UPROPERTY() и подобных", not?["annotations"]);
            Add(other, "члены, созданные макросами", not?["made"]);
            if (other.Count > 0)
            {
                notes.Add("То же имя, но не о том: " + string.Join("; ", other));
            }
            var left = new List<string>();
            Add(left, "только как текст в макросе", answer["only_as_text"]);
            Add(left, "неясные, которые не подходят по аргументам или виду", answer["not_counted"]);
            Add(left, "другие использования", answer["other_uses"]);
            if (left.Count > 0)
            {
                notes.Add("Не показано: " + string.Join("; ", left));
            }
            return notes;
        }

        private static void Add(List<string> to, string what, JToken count)
        {
            if (count != null)
            {
                to.Add($"{what}: {(long)count:N0}");
            }
        }

        private static KeyValuePair<Regex, string> Text(string english, string russian) =>
            new KeyValuePair<Regex, string>(new Regex("^(?:" + english + ")$"), russian);
    }
}
