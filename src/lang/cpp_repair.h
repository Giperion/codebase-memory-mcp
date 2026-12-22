/* The second pass over a source whose brackets do not balance, mostly one that is being typed: "void Run(int32 A," and
 * then the rest of the file. The indentation tells what was left open. Never used for a sound source. */

/* Is the bracket at `open` closed before the block or the file ends? The branches of a conditional count one after the
 * other. */
static bool is_closed(scanner_t *s, const char *open) {
    char close = *open == '(' ? ')' : ']';
    uint32_t depth = 0;
    uint32_t braces = 0;
    const char *p = open;
    if (s->budget < 0) {
        return true;
    }
    while (p < s->end) {
        if (*p == *open) {
            depth++;
        } else if (*p == close && --depth == 0) {
            break;
        } else if (*p == '{') {
            braces++;
        } else if (*p == '}' && !braces--) {
            p = s->end;
            break;
        }
        p = *p == '#' && starts_line(s, p) ? skip_directive(s, p + 1) : skip_literal_or_comment(s, p);
    }
    return !spend(s, p - open) || p < s->end;
}

/* Where to go on behind a bracket that is never closed: at a ';' or a brace, or at the next line that begins with a
 * word or a directive and is not further indented. */
static const char *behind_open_bracket(scanner_t *s, const char *open) {
    uint32_t indent = line_indent(s, open);
    const char *p = open + 1;
    while (p < s->end && *p != ';' && *p != '{' && *p != '}') {
        if (*p != '\n') {
            p = skip_literal_or_comment(s, p);
            continue;
        }
        bool ignored = false;
        p = skip_space(s, p, &ignored);
        if (p < s->end && (is_name_start(*p) || *p == '#') && line_indent(s, p) <= indent) {
            break;
        }
    }
    spend(s, p - open);
    return p;
}

/* '{' at s->p without anything in front: is it the block of a class or namespace, and not of a function? */
static bool holds_declarations(scanner_t *s) {
    bool ignored = false;
    const char *p = skip_space(s, s->p + 1, &ignored);
    const char *end = name_end(p, s->end);
    cpp_kw_t kw = cpp_keyword(p, (uint32_t)(end - p), s->plain_c);
    return (kw >= KW_VIRTUAL && kw <= KW_ENUM) || kw == KW_ACCESS;
}

/* The word at the start of a line: does it begin a declaration, and not one more member of `scope`? */
static bool is_outside(scanner_t *s, const scope_t *scope) {
    const char *end = name_end(s->p, s->end);
    cpp_kw_t kw = cpp_keyword(s->p, (uint32_t)(end - s->p), s->plain_c);
    if (scope->kind == IN_NAMESPACE || scope->close != '}' || kw == KW_ACCESS || line_indent(s, s->p) > scope->indent) {
        return false;
    }
    return kw != KW_NONE || (scope->kind == IN_CLASS && !is_caps(s->p, (uint32_t)(end - s->p)));
}

/* At the start of a declaration, or behind an enumerator: ends the types whose '}' is missing. What stands beside
 * "class X" is no member. */
static void end_open_types(scanner_t *s) {
    while (s->st.scopes && starts_line(s, s->p) && is_outside(s, top_scope(s))) {
        if (s->st.count) {
            finish_lost(s); /* the last enumerator */
        }
        uint16_t annotations = s->st.flags;
        pop_scope(s);
        new_declaration(s);
        s->st.flags = annotations;
        s->line_start = true;
    }
}
