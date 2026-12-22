/*
 * test_cs_lsp_bench.c — Resolution rate of the C# engine on an ordinary source file:
 * usings, records, interfaces, inheritance, generics, async, LINQ, method chains and
 * common library calls. At least 45% of the calls must resolve, within a time budget.
 */
#include "test_framework.h"
#include "cbm.h"
#include "foundation/platform.h"
#include "lsp/cs_lsp.h"
#include <stdlib.h>

static const char *bench_source =
    "global using System;\n"
    "using System.Collections.Generic;\n"
    "using System.Linq;\n"
    "using System.Text;\n"
    "using System.Threading.Tasks;\n"
    "using static System.Math;\n"
    "using Ints = System.Collections.Generic.List<int>;\n"
    "\n"
    "namespace Bench.App;\n"
    "\n"
    "public enum Status { Active, Disabled, Pending }\n"
    "\n"
    "public interface IRepository\n"
    "{\n"
    "    User Find(int id);\n"
    "    Task<User> FindAsync(int id);\n"
    "}\n"
    "\n"
    "public record Address(string Street, string City)\n"
    "{\n"
    "    public string Full() { return Street + \", \" + City; }\n"
    "}\n"
    "\n"
    "public class User\n"
    "{\n"
    "    public int Id { get; set; }\n"
    "    public string Name { get; set; }\n"
    "    public Address Home { get; set; }\n"
    "    public Status State { get; set; }\n"
    "    public User(int id, string name) { Id = id; Name = name; }\n"
    "    public string Display() { return Name.ToUpper(); }\n"
    "    public string Greeting() => \"Hi \" + Name.Trim();\n"
    "    public string City() { return Home.City; }\n"
    "}\n"
    "\n"
    "public class BaseService\n"
    "{\n"
    "    protected readonly StringBuilder _log = new StringBuilder();\n"
    "    public virtual string Tag() { return \"base\"; }\n"
    "    public void Note(string m) { _log.Append(m).Append(';'); }\n"
    "    public string Dump() { return _log.ToString(); }\n"
    "}\n"
    "\n"
    "public class UserService : BaseService, IRepository\n"
    "{\n"
    "    private readonly Dictionary<int, User> _users = new Dictionary<int, User>();\n"
    "    private readonly List<User> _all = new List<User>();\n"
    "\n"
    "    public override string Tag() { return \"users\"; }\n"
    "\n"
    "    public void Add(User u)\n"
    "    {\n"
    "        _users.Add(u.Id, u);\n"
    "        _all.Add(u);\n"
    "        Note(u.Display());\n"
    "    }\n"
    "\n"
    "    public User Find(int id)\n"
    "    {\n"
    "        if (_users.ContainsKey(id))\n"
    "        {\n"
    "            var u = _users[id];\n"
    "            u.Display();\n"
    "            return u;\n"
    "        }\n"
    "        return null;\n"
    "    }\n"
    "\n"
    "    public async Task<User> FindAsync(int id)\n"
    "    {\n"
    "        await Task.Delay(1);\n"
    "        var u = Find(id);\n"
    "        return u;\n"
    "    }\n"
    "\n"
    "    public List<string> ActiveNames()\n"
    "    {\n"
    "        return _all\n"
    "            .Where(x => x.State == Status.Active)\n"
    "            .Select(x => x.Display())\n"
    "            .ToList();\n"
    "    }\n"
    "\n"
    "    public int Count() { return _all.Count(); }\n"
    "\n"
    "    public string FirstCity()\n"
    "    {\n"
    "        var first = _all.First();\n"
    "        return first.City();\n"
    "    }\n"
    "\n"
    "    public void Each()\n"
    "    {\n"
    "        foreach (var u in _all)\n"
    "        {\n"
    "            u.Greeting();\n"
    "            this.Note(u.Name);\n"
    "        }\n"
    "    }\n"
    "}\n"
    "\n"
    "public class Calculator\n"
    "{\n"
    "    public double Hypotenuse(double a, double b)\n"
    "    {\n"
    "        return Sqrt(Pow(a, 2) + Pow(b, 2));\n"
    "    }\n"
    "    public T Echo<T>(T value) { return value; }\n"
    "}\n"
    "\n"
    "public class Program\n"
    "{\n"
    "    public static string Render(UserService svc)\n"
    "    {\n"
    "        var sb = new StringBuilder();\n"
    "        var names = svc.ActiveNames();\n"
    "        foreach (var n in names)\n"
    "        {\n"
    "            sb.Append(n).Append('\\n');\n"
    "        }\n"
    "        return sb.ToString();\n"
    "    }\n"
    "\n"
    "    public static void Main()\n"
    "    {\n"
    "        var svc = new UserService();\n"
    "        var a = new Address(\"1 St\", \"Town\");\n"
    "        var u = new User(1, \"alice\");\n"
    "        u.Home = a;\n"
    "        svc.Add(u);\n"
    "        var found = svc.Find(1);\n"
    "        found.Display();\n"
    "        found.City();\n"
    "        var c = new Calculator();\n"
    "        var h = c.Hypotenuse(3.0, 4.0);\n"
    "        Console.WriteLine(h.ToString());\n"
    "        var rendered = Render(svc);\n"
    "        Console.WriteLine(rendered.Trim());\n"
    "        var addr = a.Full();\n"
    "        Console.WriteLine(addr);\n"
    "        svc.Tag();\n"
    "        svc.Dump();\n"
    "        Ints xs = new Ints();\n"
    "        xs.Add(svc.Count());\n"
    "    }\n"
    "}\n";

TEST(cslsp_bench_resolution_ratio) {
    int slen = (int)strlen(bench_source);

    uint64_t start = cbm_now_ns();
    CBMFileResult *r = cbm_extract_file(bench_source, slen, CBM_LANG_CSHARP,
                                        "test", "bench.cs", 0, NULL, NULL);
    double ms = (double)(cbm_now_ns() - start) / 1000000.0;
    ASSERT_NOT_NULL(r);

    int calls = r->calls.count;
    int resolved = r->resolved_calls.count;
    int high_conf = 0;
    for (int i = 0; i < r->resolved_calls.count; i++) {
        if (r->resolved_calls.items[i].confidence >= 0.90f) high_conf++;
    }
    int loc = 0;
    for (const char *p = bench_source; *p; p++) {
        if (*p == '\n') loc++;
    }
    double ratio = calls > 0 ? (double)resolved / (double)calls : 0.0;
    double hi_ratio = calls > 0 ? (double)high_conf / (double)calls : 0.0;

    printf("    cs bench: %d lines, %d calls, %d resolved (%.0f%%), "
           "%d high-conf (%.0f%%), %.2f ms\n",
           loc, calls, resolved, ratio * 100.0, high_conf, hi_ratio * 100.0,
           ms);

    /* Free the result BEFORE asserting so a budget miss doesn't leak. */
    cbm_free_result(r);

    /* Constructors without an indexed target, library calls and calls inside LINQ
     * lambdas stay below full resolution. */
    ASSERT_GTE(calls, 20);
    ASSERT_GTE(resolved * 100, calls * 45);
    ASSERT(ms < 200.0);
    PASS();
}

SUITE(cs_lsp_bench) {
    RUN_TEST(cslsp_bench_resolution_ratio);
}
