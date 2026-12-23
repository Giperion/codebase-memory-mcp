/*
 * cs_net.c — what the C# engine knows about .NET: tables, no logic.
 */
#include "cs_world.h"
#include <string.h>

static bool in_list(CsStr name, const char *list) {
    /* `list` is " a b c ": names between single spaces. */
    if (name.n <= 0) {
        return false;
    }
    for (const char *p = strchr(list, ' '); p && p[1]; p = strchr(p + 1, ' ')) {
        if (strncmp(p + 1, name.s, (size_t)name.n) == 0 && p[1 + name.n] == ' ') {
            return true;
        }
    }
    return false;
}

static const char k_sequences[] =
    " Array List IList IEnumerable ICollection IReadOnlyList IReadOnlyCollection IReadOnlySet HashSet ISet SortedSet"
    " Queue Stack LinkedList ConcurrentBag ConcurrentQueue ConcurrentStack BlockingCollection ObservableCollection"
    " ReadOnlyCollection ReadOnlyObservableCollection Collection BindingList ImmutableArray ImmutableList"
    " IImmutableList ImmutableHashSet IImmutableSet ImmutableSortedSet ImmutableQueue ImmutableStack FrozenSet"
    " IQueryable IOrderedQueryable IOrderedEnumerable IAsyncEnumerable IEnumerator IAsyncEnumerator IAsyncCursor"
    " Span ReadOnlySpan Memory ReadOnlyMemory ArraySegment ReadOnlySequence ParallelQuery OrderedParallelQuery"
    " RepeatedField IFindFluent IAsyncCursorSource SourceList Builder ";

static const char k_maps[] =
    " Dictionary IDictionary IReadOnlyDictionary ConcurrentDictionary SortedDictionary SortedList OrderedDictionary"
    " ImmutableDictionary IImmutableDictionary ImmutableSortedDictionary FrozenDictionary MapField KeyedCollection ";

bool cs_net_is_map(CsStr type) {
    return in_list(type, k_maps);
}

const CsType *cs_net_item(CBMArena *a, const CsType *t) {
    if (!t || t->kind != CS_EXTERNAL) {
        return NULL;
    }
    if (t->argc == 1 && (t->name.n == 0 || in_list(t->name, k_sequences))) {
        return t->args[0]; /* also of a library type nobody could name, over that argument */
    }
    if (t->argc == 2 && cs_net_is_map(t->name)) {
        return cs_new_type(a, CS_EXTERNAL, -1, cs_str("KeyValuePair"), t->args, 2);
    }
    if (t->argc == 2 && cs_str_eq(t->name, "ILookup")) {
        return cs_new_type(a, CS_EXTERNAL, -1, cs_str("IGrouping"), t->args, 2);
    }
    if (t->argc == 2 && cs_str_eq(t->name, "IGrouping")) {
        return t->args[1];
    }
    if (t->argc == 0 && cs_str_eq(t->name, "String")) {
        return cs_external(a, "Char", NULL);
    }
    return NULL;
}

/* Rows for the kinds of receivers; the names of a row are " a b ". */
typedef struct {
    CsRule rule;
    const char *names;
} CsRuleRow;

static const CsRuleRow k_sequence_rules[] = {
    {CS_RULE_SEQ, " Where OrderBy OrderByDescending ThenBy ThenByDescending Order OrderDescending Reverse Skip SkipLast"
                  " SkipWhile Take TakeLast TakeWhile Distinct DistinctBy Concat Append Prepend ToList ToArray ToHashSet"
                  " ToListAsync ToArrayAsync AsEnumerable AsQueryable AsParallel AsReadOnly AsSpan AsMemory Union"
                  " UnionBy Intersect IntersectBy Except ExceptBy DefaultIfEmpty FindAll GetRange GetEnumerator"
                  " GetAsyncEnumerator Slice ToImmutableArray ToImmutableList ToImmutableHashSet ToFrozenSet Span Memory"
                  " WithCancellation ToSortedSet Shuffle Add AddRange Remove Insert Sort Limit Chunk "},
    {CS_RULE_ITEM, " First FirstOrDefault Last LastOrDefault Single SingleOrDefault ElementAt ElementAtOrDefault Find"
                   " FindLast MinBy MaxBy Dequeue Pop Peek Current Min Max FirstAsync FirstOrDefaultAsync"
                   " SingleOrDefaultAsync SingleAsync LastOrDefaultAsync Aggregate "},
    {CS_RULE_LAMBDA_SEQ, " Select ConvertAll SelectAsync "},
    {CS_RULE_LAMBDA_FLAT, " SelectMany "},
    {CS_RULE_TARG_SEQ, " OfType Cast "},
    {CS_RULE_GROUPS, " GroupBy ToLookup "},
    {CS_RULE_MAP, " ToDictionary ToImmutableDictionary ToFrozenDictionary ToSortedDictionary ToDictionaryAsync "},
};

static const CsRuleRow k_map_rules[] = {
    {CS_RULE_VALUE, " GetValueOrDefault GetOrAdd AddOrUpdate GetAlternateLookup "},
    {CS_RULE_KEYS, " Keys "},
    {CS_RULE_VALUES, " Values "},
};

static const CsRuleRow k_other_rules[] = {
    {CS_RULE_STRING, " ToString ToUpper ToLower ToUpperInvariant ToLowerInvariant Trim TrimStart TrimEnd Replace"
                     " Substring PadLeft PadRight Insert GetFileName GetFileNameWithoutExtension GetExtension"
                     " GetDirectoryName GetFullPath ReadAllText ReadAllTextAsync ReadToEnd ReadToEndAsync Format"
                     " GetString ReadLine ReadLineAsync NewLine "},
    {CS_RULE_SELF, " ConfigureAwait Clone OrElse WaitAsync "},
};

static CsRule rule_in(const CsRuleRow *rows, size_t count, CsStr member) {
    for (size_t i = 0; i < count; i++) {
        if (in_list(member, rows[i].names)) {
            return rows[i].rule;
        }
    }
    return CS_RULE_NONE;
}
#define RULE_IN(rows, member) rule_in(rows, sizeof(rows) / sizeof((rows)[0]), member)

CsRule cs_net_rule(const CsType *recv, CsStr member) {
    CsStr type = recv->name;
    if (cs_net_is_map(type)) {
        CsRule r = RULE_IN(k_map_rules, member);
        return r ? r : RULE_IN(k_sequence_rules, member);
    }
    if (in_list(type, k_sequences) || cs_str_eq(type, "ILookup") || cs_str_eq(type, "IGrouping")) {
        if (cs_str_eq(type, "IGrouping") && cs_str_eq(member, "Key")) {
            return CS_RULE_KEY;
        }
        return RULE_IN(k_sequence_rules, member);
    }
    if (in_list(type, " Task ValueTask ConfiguredTaskAwaitable TaskAwaiter ")) {
        if (cs_str_eq(member, "Result") || cs_str_eq(member, "GetResult")) {
            return CS_RULE_ARG;
        }
        if (cs_str_eq(member, "GetAwaiter")) {
            return CS_RULE_SELF;
        }
        if (cs_str_eq(member, "FromResult")) {
            return CS_RULE_TASK_OF_ARG;
        }
        if (cs_str_eq(member, "Run") || cs_str_eq(member, "StartNew")) {
            return CS_RULE_LAMBDA;
        }
        if (cs_str_eq(member, "WhenAll")) {
            return CS_RULE_FIRST_ARG;
        }
    }
    if (cs_str_eq(type, "StringBuilder") && in_list(member, " Append AppendLine AppendFormat AppendJoin Insert Remove"
                                                            " Replace Clear ")) {
        return CS_RULE_SELF;
    }
    if (cs_str_eq(type, "Tuple") && recv->argc >= 2) {
        return cs_str_eq(member, "Item1") ? CS_RULE_KEY : cs_str_eq(member, "Item2") ? CS_RULE_VALUE : CS_RULE_NONE;
    }
    if (cs_str_eq(type, "TaskCompletionSource") && cs_str_eq(member, "Task")) {
        return CS_RULE_TASK_OF_ARG;
    }
    if (cs_str_eq(type, "KeyValuePair")) {
        return cs_str_eq(member, "Key") ? CS_RULE_KEY : cs_str_eq(member, "Value") ? CS_RULE_VALUE : CS_RULE_NONE;
    }
    if (recv->argc == 1 && in_list(member, " Value Object Target Current CurrentValue Item Task GetOrCreate ")) {
        return CS_RULE_ARG; /* Lazy, Nullable, StrongBox, IOptions, AsyncLocal, Mock ... */
    }
    if (cs_str_eq(type, "Assert")) {
        return in_list(member, " Single ContainsSingle ") ? CS_RULE_FIRST_ARG_ITEM
               : cs_str_eq(member, "NotNull")             ? CS_RULE_FIRST_ARG
                                                          : CS_RULE_NONE;
    }
    if (cs_str_eq(type, "Array") || cs_str_eq(type, "Enumerable")) {
        return cs_str_eq(member, "Empty") ? CS_RULE_TARG_SEQ : CS_RULE_NONE;
    }
    return RULE_IN(k_other_rules, member);
}

/* Methods that many types of .NET have, too. */
static const char k_common[] =
    " Abort Accept Add AddAsync AddRange All Any Append AppendAsync AppendFormat AppendLine Apply AsMemory AsSpan AsTask"
    " Attribute Average Begin BeginInvoke Bind Build Cancel CancelAsync CanExecute Cast Clear Clone Close CloseAsync"
    " Combine Compare CompareTo Complete CompleteAsync Compute Concat Configure ConfigureAwait ConfigureServices Connect"
    " ConnectAsync Contains ContainsKey ContainsValue ContinueWith Convert Copy CopyTo CopyToAsync Count Create"
    " CreateAsync CreateInstance Delete DeleteAsync Dequeue Descendants Deserialize Detach Dispose DisposeAsync"
    " Distinct Element Elements Empty Enqueue End EndInvoke EndsWith Enter EnumerateArray EnumerateObject Equals Error"
    " Except Execute ExecuteAsync Exists Exit Fail Filter FindAsync Find FindAll First FirstOrDefault Flush FlushAsync"
    " Focus ForEach Format Get GetAsync GetAttribute GetAwaiter GetBytes GetChildren GetEnumerator GetHashCode GetItem"
    " GetLength GetName GetOrAdd GetProperty GetRange GetResult GetService GetStream GetString GetType GetValue"
    " GetValueOrDefault GetValues GroupBy HasFlag Hide IndexOf Increment Initialize Insert Intersect Invalidate Invoke"
    " InvokeAsync IsEmpty IsMatch Join Kill Last LastIndexOf LastOrDefault Load LoadAsync Lock Log LogCritical LogDebug"
    " LogError LogInformation LogTrace LogWarning Map Match Matches Max Min Move MoveNext MoveNextAsync New Next Notify"
    " Open OpenAsync OrderBy OrderByDescending Parse Peek Pop Post PostAsync Print Push Put Raise Read ReadAsync"
    " ReadAllBytes ReadAllText ReadByte ReadInt32 ReadLine ReadLineAsync ReadString ReadToEnd ReadToEndAsync ReadUInt32"
    " Receive Refresh Register Release Remove RemoveAll RemoveAt Replace Report Reset Resolve Restart Resume Return"
    " Returns Reverse Round Run RunAsync Save SaveAsync Seek Select SelectMany Send SendAsync SequenceEqual Serialize Set"
    " SetAttribute SetException SetResult SetValue Setup Show ShowDialog Shutdown Signal Single SingleOrDefault Skip Slice"
    " Sort Split Start StartAsync StartsWith Stop StopAsync Substring Subscribe Sum Sync Take ThenBy Throw To ToArray"
    " ToBase64String ToDictionary ToHashSet ToImmutableArray ToList ToLower ToLowerInvariant ToString ToUpper"
    " ToUpperInvariant Trim TrimEnd TrimStart TryAdd TryDequeue TryGet TryGetProperty TryGetValue TryParse TryRead"
    " TryRemove TryWrite Union Unlock Unsubscribe Update UpdateAsync Use Validate Value Verify Wait WaitAsync WaitForExit"
    " WaitForExitAsync WaitOne WhenAll WhenAny Where WithCancellation Write WriteAllText WriteAsync WriteByte WriteLine"
    " WriteLineAsync WriteTo Zip ";

bool cs_net_common_name(CsStr name) {
    return in_list(name, k_common);
}

/* Methods projects declare extensions for although the type has them; { types, methods }. */
static const char *const k_own[][2] = {
    {" StringBuilder ", " Append AppendLine AppendFormat AppendJoin Insert Remove Replace Clear ToString CopyTo "},
    {" String ", " Split Trim TrimStart TrimEnd Replace Contains StartsWith EndsWith IndexOf LastIndexOf Substring Equals"
                 " CompareTo ToUpper ToLower ToString PadLeft PadRight Insert Remove "},
    {" List Collection ObservableCollection HashSet SortedSet ISet IList ICollection ",
     " Add Remove Contains Clear CopyTo "},
    {" List ", " AddRange Insert InsertRange RemoveAt RemoveAll RemoveRange IndexOf LastIndexOf Sort Find FindAll"
               " FindIndex FindLast FindLastIndex ForEach ToArray ConvertAll GetRange BinarySearch Exists TrueForAll"
               " AsReadOnly Reverse "},
    {" Span ReadOnlySpan Memory ReadOnlyMemory ArraySegment ", " Slice CopyTo TryCopyTo ToArray Clear Fill "},
    {" Dictionary IDictionary ConcurrentDictionary SortedDictionary IReadOnlyDictionary ", " ContainsKey TryGetValue "},
    {" Dictionary IDictionary SortedDictionary ", " Add Remove Clear "},
    {" HttpClient ", " GetAsync PostAsync PutAsync DeleteAsync SendAsync PatchAsync "},
    {" BinaryReader ", " Read ReadByte ReadBytes ReadInt32 ReadUInt32 ReadInt64 ReadUInt64 ReadString ReadBoolean "},
    {" Stream FileStream MemoryStream ", " Read ReadAsync Write WriteAsync CopyTo CopyToAsync Flush FlushAsync Seek "},
    {" Task ", " Wait WaitAsync ContinueWith ConfigureAwait "},
};

bool cs_net_declares(CsStr type, CsStr method) {
    for (size_t i = 0; i < sizeof(k_own) / sizeof(k_own[0]); i++) {
        if (in_list(type, k_own[i][0]) && in_list(method, k_own[i][1])) {
            return true;
        }
    }
    return false;
}

/* " from:to " for library types whose names do not say it. */
static const char *const k_converts[] = {
    "String:IEnumerable", "WebApplication:IApplicationBuilder", "WebApplication:IEndpointRouteBuilder",
    "WebApplication:IHost", "ServiceProvider:IServiceProvider", "DateTime:IComparable",
};

static bool ends_with(CsStr s, CsStr tail) {
    return tail.n > 0 && s.n >= tail.n && strncmp(s.s + s.n - tail.n, tail.s, (size_t)tail.n) == 0;
}

bool cs_net_converts(CsStr from, CsStr to) {
    if (from.n == to.n && strncmp(from.s, to.s, (size_t)to.n) == 0) {
        return true;
    }
    if (cs_str_eq(to, "Object")) {
        return true;
    }
    bool seq_from = in_list(from, k_sequences);
    bool map_from = cs_net_is_map(from);
    if (seq_from || map_from) {
        if (in_list(to, " IEnumerable ICollection IReadOnlyCollection ")) {
            return true;
        }
        if (seq_from && in_list(to, " IList IReadOnlyList ISet IReadOnlySet IQueryable ")) {
            return !in_list(from, " IEnumerable ICollection IReadOnlyCollection ");
        }
        if (map_from && in_list(to, " IDictionary IReadOnlyDictionary ")) {
            return true;
        }
        if (in_list(to, " ReadOnlySpan ReadOnlyMemory Span Memory ")) {
            return in_list(from, " Array Span Memory ");
        }
        return false;
    }
    /* FileStream is a Stream, a JsonException is an Exception, a Logger is an ILogger. */
    if (to.n > 2 && to.s[0] == 'I' && to.s[1] >= 'A' && to.s[1] <= 'Z') {
        CsStr plain = {to.s + 1, to.n - 1};
        if (ends_with(from, plain)) {
            return true;
        }
    } else if (ends_with(from, to)) {
        return true;
    }
    for (size_t i = 0; i < sizeof(k_converts) / sizeof(k_converts[0]); i++) {
        const char *colon = strchr(k_converts[i], ':');
        CsStr f = {k_converts[i], (int)(colon - k_converts[i])};
        if (f.n == from.n && strncmp(f.s, from.s, (size_t)f.n) == 0 && cs_str_eq(to, colon + 1)) {
            return true;
        }
    }
    return false;
}

int cs_net_delegate(const CsType *t, const CsType *const **params, const CsType **ret) {
    *ret = NULL;
    *params = NULL;
    if (!t || t->kind != CS_EXTERNAL) {
        return -1;
    }
    if (t->argc == 1 && cs_str_eq(t->name, "Expression")) {
        return cs_net_delegate(t->args[0], params, ret);
    }
    *params = t->args;
    if (cs_str_eq(t->name, "Func") && t->argc > 0) {
        *ret = t->args[t->argc - 1];
        return t->argc - 1;
    }
    if (cs_str_eq(t->name, "Converter") && t->argc == 2) {
        *ret = t->args[1];
        return 1;
    }
    if (cs_str_eq(t->name, "Action") || cs_str_eq(t->name, "Predicate")) {
        return t->argc;
    }
    if (cs_str_eq(t->name, "Comparison") && t->argc == 1) {
        static _Thread_local const CsType *pair[2];
        pair[0] = pair[1] = t->args[0];
        *params = pair;
        return 2;
    }
    return -1;
}

const char *cs_net_keyword(CsStr name) {
    static const char *const words[][2] = {
        {"int", "Int32"},     {"uint", "UInt32"},   {"long", "Int64"},     {"ulong", "UInt64"},   {"short", "Int16"},
        {"ushort", "UInt16"}, {"byte", "Byte"},     {"sbyte", "SByte"},    {"float", "Single"},   {"double", "Double"},
        {"decimal", "Decimal"}, {"bool", "Boolean"}, {"char", "Char"},     {"string", "String"},  {"object", "Object"},
        {"nint", "IntPtr"},   {"nuint", "UIntPtr"}, {"void", "Void"},
    };
    if (name.n < 3 || name.n > 7 || name.s[0] < 'a' || name.s[0] > 'z') {
        return NULL;
    }
    for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); i++) {
        if (cs_str_eq(name, words[i][0])) {
            return words[i][1];
        }
    }
    return NULL;
}
