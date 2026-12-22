// From characters to commands: the tokens of the shell language and its grammar.

#include <stdlib.h>
#include <string.h>

#include "input.h"
#include "sh.h"

enum token {
    T_EOF,
    T_NEWLINE,
    T_WORD,
    T_IONUMBER,
    T_AND_IF,
    T_OR_IF,
    T_DSEMI,
    T_SEMI,
    T_AMP,
    T_PIPE,
    T_LPAREN,
    T_RPAREN,
    T_LESS,
    T_GREAT,
    T_DLESS,
    T_DLESSDASH,
    T_DGREAT,
    T_LESSAND,
    T_GREATAND,
    T_LESSGREAT,
    T_CLOBBER,
};

#define HEREDOCS_MAX 16

struct parser {
    struct input *in;
    struct arena *a;
    // the token that comes next, once it has been read
    int have;
    int tok;
    char *text;
    // here-documents whose lines follow the line being read
    struct redir *pending[HEREDOCS_MAX];
    int npending;
    int error;
    // the next word is to be looked at as an alias even if it does not begin a command: it
    // begins the text an alias was replaced by
    int alias_next;
};

static struct node *parse_list(struct parser *p, int toplevel);
static struct node *parse_cmd(struct parser *p);
static int scan_dollar(struct parser *p, struct buf *w);
static int scan_double(struct parser *p, struct buf *w);

// A command given up with the interrupt key is cut short wherever it had got to, which is
// not a mistake to tell anyone about.
#define complain(...)          \
    do {                       \
        if (!sh.interrupted)   \
            warn(__VA_ARGS__); \
    } while (0)

static void syntax_error(struct parser *p, const char *what)
{
    if (!p->error) {
        sh.line = input_line(p->in);
        complain("syntax error: %s", what);
    }
    p->error = 1;
}

static const char *token_name(const struct parser *p)
{
    static const char *const names[] = { "end of file", "newline", "", "", "&&", "||", ";;", ";", "&", "|", "(",
                                         ")", "<", ">", "<<", "<<-", ">>", "<&", ">&", "<>", ">|" };

    return p->tok == T_WORD || p->tok == T_IONUMBER ? p->text : names[p->tok];
}

static void unexpected(struct parser *p)
{
    if (!p->error) {
        sh.line = input_line(p->in);
        complain("syntax error: unexpected %s", token_name(p));
    }
    p->error = 1;
}

// ---- tokens

static int is_meta(int c)
{
    return c < 0 || c == ' ' || c == '\t' || c == '\n' || c == '|' || c == '&' || c == ';' || c == '(' || c == ')' ||
           c == '<' || c == '>';
}

static int scan_single(struct parser *p, struct buf *w)
{
    for (;;) {
        int c = input_getc(p->in);

        if (c < 0) {
            syntax_error(p, "a ' with none to end it");
            return -1;
        }
        buf_putc(w, c);
        if (c == '\'')
            return 0;
    }
}

static int scan_backtick(struct parser *p, struct buf *w)
{
    for (;;) {
        int c = input_getc(p->in);

        if (c < 0) {
            syntax_error(p, "a ` with none to end it");
            return -1;
        }
        buf_putc(w, c);
        if (c == '`')
            return 0;
        if (c == '\\' && (c = input_getc(p->in)) >= 0)
            buf_putc(w, c);
    }
}

// The rest of a ${...}, of which "${" has been taken.
static int scan_braces(struct parser *p, struct buf *w, int in_double)
{
    for (;;) {
        int c = input_getc(p->in), err = 0;

        if (c < 0) {
            syntax_error(p, "a ${ with no } to end it");
            return -1;
        }
        buf_putc(w, c);
        if (c == '}')
            return 0;
        if (c == '\\') {
            if ((c = input_getc(p->in)) >= 0)
                buf_putc(w, c);
        } else if (c == '\'' && !in_double) {
            err = scan_single(p, w);
        } else if (c == '"') {
            err = scan_double(p, w);
        } else if (c == '`') {
            err = scan_backtick(p, w);
        } else if (c == '$') {
            err = scan_dollar(p, w);
        }
        if (err)
            return err;
    }
}

// The rest of a $((...)), of which "$((" has been taken.
static int scan_arith(struct parser *p, struct buf *w)
{
    int depth = 0;

    for (;;) {
        int c = input_getc(p->in);

        if (c < 0) {
            syntax_error(p, "a $(( with no )) to end it");
            return -1;
        }
        buf_putc(w, c);
        if (c == '(') {
            depth++;
        } else if (c == ')') {
            if (depth > 0) {
                depth--;
                continue;
            }
            c = input_getc(p->in);
            if (c != ')') {
                syntax_error(p, "a $(( with no )) to end it");
                return -1;
            }
            buf_putc(w, c);
            return 0;
        } else if (c == '$') {
            if (scan_dollar(p, w))
                return -1;
        }
    }
}

// The rest of a $(...), of which "$(" has been taken. Where it ends can only be found by
// parsing the commands in it, which are kept as they were written to be parsed again each
// time the word is expanded.
static int scan_command(struct parser *p, struct buf *w)
{
    struct parser sub = { .in = p->in, .a = arena_new() };
    struct recorder r;

    input_record(p->in, &r);
    parse_list(&sub, 0);
    if (!sub.error && (!sub.have || sub.tok != T_RPAREN)) {
        sub.error = 1;
        sh.line = input_line(p->in);
        complain("syntax error: a $( with no ) to end it");
    }
    input_record_end(p->in, &r);
    arena_free(sub.a);
    if (sub.error) {
        buf_free(&r.text);
        p->error = 1;
        return -1;
    }
    buf_put(w, r.text.s, r.text.len);
    buf_free(&r.text);
    return 0;
}

// What follows a $, which has been taken.
static int scan_dollar(struct parser *p, struct buf *w)
{
    int c = input_getc(p->in);

    if (c == '{') {
        buf_putc(w, c);
        return scan_braces(p, w, 0);
    }
    if (c == '(') {
        buf_putc(w, c);
        c = input_getc(p->in);
        if (c == '(') {
            buf_putc(w, c);
            return scan_arith(p, w);
        }
        input_ungetc(p->in, c);
        return scan_command(p, w);
    }
    input_ungetc(p->in, c);
    return 0;
}

static int scan_double(struct parser *p, struct buf *w)
{
    for (;;) {
        int c = input_getc(p->in), err = 0;

        if (c < 0) {
            syntax_error(p, "a \" with none to end it");
            return -1;
        }
        if (c == '\\') {
            int next = input_getc(p->in);

            // a line that ends with a backslash goes on with the next
            if (next == '\n')
                continue;
            buf_putc(w, c);
            if (next >= 0)
                buf_putc(w, next);
            continue;
        }
        buf_putc(w, c);
        if (c == '"')
            return 0;
        if (c == '$')
            err = scan_dollar(p, w);
        else if (c == '`')
            err = scan_backtick(p, w);
        if (err)
            return err;
    }
}

static int read_word(struct parser *p)
{
    struct buf w = { 0 };
    int c, err = 0;

    buf_reset(&w);
    for (;;) {
        c = input_getc(p->in);
        if (is_meta(c)) {
            input_ungetc(p->in, c);
            break;
        }
        if (c == '\\') {
            int next = input_getc(p->in);

            if (next == '\n')
                continue;
            buf_putc(&w, c);
            if (next >= 0)
                buf_putc(&w, next);
            continue;
        }
        buf_putc(&w, c);
        if (c == '\'')
            err = scan_single(p, &w);
        else if (c == '"')
            err = scan_double(p, &w);
        else if (c == '`')
            err = scan_backtick(p, &w);
        else if (c == '$')
            err = scan_dollar(p, &w);
        if (err)
            break;
    }
    p->text = arena_strdup(p->a, w.s);
    // digits right before a < or > say which descriptor is redirected
    int number = w.len > 0 && (c == '<' || c == '>') && strspn(w.s, "0123456789") == w.len;
    buf_free(&w);
    return number ? T_IONUMBER : T_WORD;
}

// Reads the lines of the here-documents that the line just ended asked for.
static void read_heredocs(struct parser *p)
{
    for (int i = 0; i < p->npending; i++) {
        struct redir *r = p->pending[i];
        struct buf body = { 0 }, line = { 0 };

        buf_reset(&body);
        for (;;) {
            int c;

            buf_reset(&line);
            while ((c = input_getc(p->in)) >= 0 && c != '\n')
                buf_putc(&line, c);

            const char *text = line.s;
            while (r->strip_tabs && *text == '\t')
                text++;
            if (strcmp(text, r->delimiter) == 0)
                break;
            if (c < 0 && !line.len) {
                sh.line = input_line(p->in);
                warn("here-document ended by the end of the input, not by %s", r->delimiter);
                break;
            }
            buf_puts(&body, text);
            buf_putc(&body, '\n');
        }
        r->body = arena_strdup(p->a, body.s);
        buf_free(&body);
        buf_free(&line);
    }
    p->npending = 0;
}

static int lex(struct parser *p)
{
    struct input *in = p->in;
    int c;

    for (;;) {
        c = input_getc(in);
        if (c == ' ' || c == '\t')
            continue;
        if (c == '\\') {
            int next = input_getc(in);

            if (next == '\n')
                continue;
            input_ungetc(in, next);
        } else if (c == '#') {
            while ((c = input_getc(in)) >= 0 && c != '\n')
                ;
        }
        break;
    }
    // An alias whose text was all read before this character cannot have given the token, and
    // may be put in again by it.
    input_alias_settle(in);
    if (c >= 0 && c != '\n')
        in->continued = 1;

    int next;
    switch (c) {
    case -1:
        return T_EOF;
    case '\n':
        read_heredocs(p);
        return T_NEWLINE;
    case '&':
        if ((next = input_getc(in)) == '&')
            return T_AND_IF;
        input_ungetc(in, next);
        return T_AMP;
    case '|':
        if ((next = input_getc(in)) == '|')
            return T_OR_IF;
        input_ungetc(in, next);
        return T_PIPE;
    case ';':
        if ((next = input_getc(in)) == ';')
            return T_DSEMI;
        input_ungetc(in, next);
        return T_SEMI;
    case '(':
        return T_LPAREN;
    case ')':
        return T_RPAREN;
    case '<':
        next = input_getc(in);
        if (next == '<') {
            if ((next = input_getc(in)) == '-')
                return T_DLESSDASH;
            input_ungetc(in, next);
            return T_DLESS;
        }
        if (next == '&')
            return T_LESSAND;
        if (next == '>')
            return T_LESSGREAT;
        input_ungetc(in, next);
        return T_LESS;
    case '>':
        next = input_getc(in);
        if (next == '>')
            return T_DGREAT;
        if (next == '&')
            return T_GREATAND;
        if (next == '|')
            return T_CLOBBER;
        input_ungetc(in, next);
        return T_GREAT;
    default:
        input_ungetc(in, c);
        return read_word(p);
    }
}

static int peek(struct parser *p)
{
    if (!p->have) {
        p->tok = p->error ? T_EOF : lex(p);
        p->have = 1;
    }
    return p->error ? T_EOF : p->tok;
}

static void advance(struct parser *p)
{
    peek(p);
    p->have = 0;
}

static int is_word(struct parser *p, const char *word)
{
    return peek(p) == T_WORD && strcmp(p->text, word) == 0;
}

static void expect_word(struct parser *p, const char *word)
{
    if (is_word(p, word)) {
        advance(p);
    } else if (!p->error) {
        sh.line = input_line(p->in);
        if (peek(p) == T_EOF)
            complain("syntax error: the input ended where \"%s\" was expected", word);
        else
            complain("syntax error: unexpected %s where \"%s\" was expected", token_name(p), word);
        p->error = 1;
    }
}

static void linebreak(struct parser *p)
{
    while (peek(p) == T_NEWLINE)
        advance(p);
}

// ---- aliases

static int is_reserved(const char *word)
{
    static const char *const words[] = { "!",    "{",  "}",   "case", "do", "done",  "elif", "else",
                                         "esac", "fi", "for", "if",   "in", "then", "until", "while" };

    for (unsigned i = 0; i < sizeof words / sizeof words[0]; i++)
        if (strcmp(word, words[i]) == 0)
            return 1;
    return 0;
}

// Puts the text of an alias in place of the word that comes next, if that is an alias's name
// and the word did not come from that alias's own text; returns whether it did.
static int expand_alias(struct parser *p)
{
    const char *value;

    if (p->in->no_aliases || peek(p) != T_WORD || is_reserved(p->text) || !(value = alias_get(p->text)) ||
        input_alias_active(p->in, p->text))
        return 0;
    input_push_alias(p->in, p->text, value);
    p->have = 0;
    p->alias_next = 1;
    return 1;
}

// ---- grammar

static struct node *new_node(struct parser *p, enum node_kind kind)
{
    struct node *n = arena_alloc(p->a, sizeof *n);

    n->kind = kind;
    n->line = input_line(p->in);
    return n;
}

static struct node *binary(struct parser *p, enum node_kind kind, struct node *left, struct node *right)
{
    struct node *n = new_node(p, kind);

    n->left = left;
    n->right = right;
    return n;
}

static void append_word(struct parser *p, struct word **list, const char *text)
{
    struct word *w = arena_alloc(p->a, sizeof *w);

    w->text = arena_strdup(p->a, text);
    while (*list)
        list = &(*list)->next;
    *list = w;
}

// Whether a word that can only end a list of commands comes next.
static int at_closer(struct parser *p)
{
    static const char *const closers[] = { "then", "else", "elif", "fi", "do", "done", "esac", "}" };

    if (peek(p) != T_WORD)
        return 0;
    for (unsigned i = 0; i < sizeof closers / sizeof closers[0]; i++)
        if (strcmp(p->text, closers[i]) == 0)
            return 1;
    return 0;
}

static int is_assignment(const char *text)
{
    const char *eq = strchr(text, '=');

    if (!eq || eq == text)
        return 0;
    for (const char *s = text; s < eq; s++) {
        int letter = (*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') || *s == '_';

        if (!letter && !(s > text && *s >= '0' && *s <= '9'))
            return 0;
    }
    return 1;
}

static int is_redir_token(int t)
{
    return t == T_IONUMBER || (t >= T_LESS && t <= T_CLOBBER);
}

// Takes the quotes off the word that ends a here-document; returns whether there were any.
static int unquote_delimiter(char *s)
{
    char *out = s;
    int quoted = 0;

    for (; *s; s++) {
        if (*s == '\'' || *s == '"') {
            quoted = 1;
        } else if (*s == '\\') {
            quoted = 1;
            if (s[1])
                *out++ = *++s;
        } else {
            *out++ = *s;
        }
    }
    *out = 0;
    return quoted;
}

static void parse_redir(struct parser *p, struct redir **list)
{
    struct redir *r = arena_alloc(p->a, sizeof *r);
    int fd = -1;

    if (peek(p) == T_IONUMBER) {
        fd = atoi(p->text);
        advance(p);
    }
    int t = peek(p);
    switch (t) {
    case T_LESS: r->op = R_IN; break;
    case T_GREAT: r->op = R_OUT; break;
    case T_DGREAT: r->op = R_APPEND; break;
    case T_CLOBBER: r->op = R_CLOBBER; break;
    case T_LESSGREAT: r->op = R_RDWR; break;
    case T_LESSAND: r->op = R_DUP_IN; break;
    case T_GREATAND: r->op = R_DUP_OUT; break;
    case T_DLESS:
    case T_DLESSDASH: r->op = R_HERE; break;
    default:
        unexpected(p);
        return;
    }
    int reads = r->op == R_IN || r->op == R_RDWR || r->op == R_DUP_IN || r->op == R_HERE;
    r->fd = fd >= 0 ? fd : reads ? 0 : 1;
    advance(p);
    if (peek(p) != T_WORD) {
        unexpected(p);
        return;
    }
    if (r->op == R_HERE) {
        char *delimiter = arena_strdup(p->a, p->text);

        r->literal = unquote_delimiter(delimiter);
        r->delimiter = delimiter;
        r->strip_tabs = t == T_DLESSDASH;
        r->body = "";
        if (p->npending == HEREDOCS_MAX) {
            syntax_error(p, "too many here-documents on one line");
            return;
        }
        p->pending[p->npending++] = r;
    } else {
        append_word(p, &r->target, p->text);
    }
    advance(p);
    while (*list)
        list = &(*list)->next;
    *list = r;
}

// A list that must have something in it, as the parts of if and while must.
static struct node *parse_body(struct parser *p)
{
    struct node *n = parse_list(p, 0);

    if (!n && !p->error) {
        if (peek(p) == T_EOF)
            syntax_error(p, "the input ended where a command was expected");
        else
            unexpected(p);
    }
    return n;
}

// "if" or "elif" comes next; the "fi" that ends the whole is taken by the last part.
static struct node *parse_if(struct parser *p)
{
    struct node *n = new_node(p, N_IF);

    advance(p);
    n->left = parse_body(p);
    expect_word(p, "then");
    n->right = parse_body(p);
    if (is_word(p, "elif")) {
        n->third = parse_if(p);
        return n;
    }
    if (is_word(p, "else")) {
        advance(p);
        n->third = parse_body(p);
    }
    expect_word(p, "fi");
    return n;
}

static struct node *parse_loop(struct parser *p, enum node_kind kind)
{
    struct node *n = new_node(p, kind);

    advance(p);
    n->left = parse_body(p);
    expect_word(p, "do");
    n->right = parse_list(p, 0);
    expect_word(p, "done");
    return n;
}

static struct node *parse_for(struct parser *p)
{
    struct node *n = new_node(p, N_FOR);

    advance(p);
    if (peek(p) != T_WORD || !is_name(p->text)) {
        unexpected(p);
        return n;
    }
    n->name = arena_strdup(p->a, p->text);
    advance(p);
    linebreak(p);
    if (is_word(p, "in")) {
        advance(p);
        n->has_in = 1;
        while (peek(p) == T_WORD) {
            append_word(p, &n->words, p->text);
            advance(p);
        }
        if (peek(p) != T_SEMI && peek(p) != T_NEWLINE) {
            unexpected(p);
            return n;
        }
        advance(p);
    } else if (peek(p) == T_SEMI) {
        advance(p);
    }
    linebreak(p);
    expect_word(p, "do");
    n->left = parse_list(p, 0);
    expect_word(p, "done");
    return n;
}

static struct node *parse_case(struct parser *p)
{
    struct node *n = new_node(p, N_CASE);
    struct case_item **last = &n->cases;

    advance(p);
    if (peek(p) != T_WORD) {
        unexpected(p);
        return n;
    }
    append_word(p, &n->words, p->text);
    advance(p);
    linebreak(p);
    expect_word(p, "in");
    linebreak(p);
    while (!p->error && !is_word(p, "esac")) {
        struct case_item *item = arena_alloc(p->a, sizeof *item);

        if (peek(p) == T_LPAREN)
            advance(p);
        for (;;) {
            if (peek(p) != T_WORD) {
                unexpected(p);
                return n;
            }
            append_word(p, &item->patterns, p->text);
            advance(p);
            if (peek(p) != T_PIPE)
                break;
            advance(p);
        }
        if (peek(p) != T_RPAREN) {
            unexpected(p);
            return n;
        }
        advance(p);
        item->body = parse_list(p, 0);
        *last = item;
        last = &item->next;
        if (peek(p) == T_DSEMI) {
            advance(p);
            linebreak(p);
        } else {
            // only the last item may go without its ;;
            linebreak(p);
            break;
        }
    }
    expect_word(p, "esac");
    return n;
}

static struct node *parse_simple(struct parser *p)
{
    struct node *n = new_node(p, N_SIMPLE);

    for (;;) {
        int t = peek(p);

        if (is_redir_token(t)) {
            parse_redir(p, &n->redirs);
            if (p->error)
                return n;
            continue;
        }
        if (t != T_WORD)
            break;
        // The name of the command can come after assignments and redirections. A word after an
        // alias whose text ended with a blank is looked at too, so that alias sudo='sudo ' works.
        if ((!n->words || p->alias_next || p->in->after_blank) && expand_alias(p))
            continue;
        p->alias_next = 0;
        if (!n->words && is_assignment(p->text)) {
            append_word(p, &n->assigns, p->text);
            advance(p);
            continue;
        }
        int first = !n->words && !n->assigns && !n->redirs;

        append_word(p, &n->words, p->text);
        advance(p);
        if (first && peek(p) == T_LPAREN) {
            // name() command
            if (!is_name(n->words->text)) {
                unexpected(p);
                return n;
            }
            advance(p);
            if (peek(p) != T_RPAREN) {
                unexpected(p);
                return n;
            }
            advance(p);
            linebreak(p);
            n->kind = N_FUNC;
            n->name = n->words->text;
            n->words = NULL;
            n->left = parse_cmd(p);
            if (!p->error && (!n->left || n->left->kind == N_SIMPLE || n->left->kind == N_FUNC))
                syntax_error(p, "the body of a function must be a compound command, such as { ...; }");
            return n;
        }
    }
    return n->words || n->assigns || n->redirs ? n : NULL;
}

// One command, or NULL if what comes next cannot begin one.
static struct node *parse_cmd(struct parser *p)
{
    struct node *n;

    // before the reserved words are looked for, since an alias can stand for an if or a loop
    while (expand_alias(p))
        ;
    int t = peek(p);

    if (t == T_LPAREN) {
        n = new_node(p, N_SUBSHELL);
        advance(p);
        n->left = parse_list(p, 0);
        if (peek(p) != T_RPAREN) {
            if (peek(p) == T_EOF)
                syntax_error(p, "the input ended where \")\" was expected");
            else
                unexpected(p);
            return n;
        }
        advance(p);
    } else if (is_word(p, "{")) {
        n = new_node(p, N_GROUP);
        advance(p);
        n->left = parse_list(p, 0);
        expect_word(p, "}");
    } else if (is_word(p, "if")) {
        n = parse_if(p);
    } else if (is_word(p, "while")) {
        n = parse_loop(p, N_WHILE);
    } else if (is_word(p, "until")) {
        n = parse_loop(p, N_UNTIL);
    } else if (is_word(p, "for")) {
        n = parse_for(p);
    } else if (is_word(p, "case")) {
        n = parse_case(p);
    } else if (at_closer(p) || is_word(p, "!") || is_word(p, "in")) {
        return NULL;
    } else {
        return parse_simple(p);
    }
    while (!p->error && is_redir_token(peek(p)))
        parse_redir(p, &n->redirs);
    return n;
}

static struct node *parse_pipeline(struct parser *p)
{
    int negate = 0;

    if (is_word(p, "!")) {
        negate = 1;
        advance(p);
    }
    struct node *n = parse_cmd(p);
    if (!n) {
        if (negate && !p->error)
            unexpected(p);
        return NULL;
    }
    while (peek(p) == T_PIPE) {
        advance(p);
        linebreak(p);
        struct node *right = parse_cmd(p);

        if (!right) {
            if (!p->error)
                peek(p) == T_EOF ? syntax_error(p, "the input ended after a |") : unexpected(p);
            return n;
        }
        n = binary(p, N_PIPE, n, right);
    }
    if (negate) {
        struct node *not = new_node(p, N_NOT);

        not->left = n;
        n = not;
    }
    return n;
}

static struct node *parse_and_or(struct parser *p)
{
    struct node *n = parse_pipeline(p);

    while (n && (peek(p) == T_AND_IF || peek(p) == T_OR_IF)) {
        enum node_kind kind = p->tok == T_AND_IF ? N_AND : N_OR;

        advance(p);
        linebreak(p);
        struct node *right = parse_pipeline(p);

        if (!right) {
            if (!p->error)
                peek(p) == T_EOF ? syntax_error(p, "the input ended after && or ||") : unexpected(p);
            return n;
        }
        n = binary(p, kind, n, right);
    }
    return n;
}

// Commands separated by ; & or the ends of lines, up to something that cannot begin a
// command. At the top level the end of a line ends the list.
static struct node *parse_list(struct parser *p, int toplevel)
{
    struct node *list = NULL;

    for (;;) {
        if (!toplevel)
            linebreak(p);
        struct node *n = parse_and_or(p);
        if (!n || p->error)
            break;

        int t = peek(p);
        if (t == T_AMP) {
            struct node *bg = new_node(p, N_BG);

            bg->left = n;
            n = bg;
        }
        list = list ? binary(p, N_SEQ, list, n) : n;
        if (t == T_NEWLINE && toplevel)
            break;
        if (t != T_AMP && t != T_SEMI && t != T_NEWLINE)
            break;
        advance(p);
    }
    return list;
}

int parse_command(struct input *in, struct arena *a, struct node **out)
{
    struct parser p = { .in = in, .a = a };

    *out = NULL;
    in->continued = 0;
    int t = peek(&p);
    if (t == T_EOF)
        return 0;
    if (t == T_NEWLINE)
        return 1;

    struct node *n = parse_list(&p, 1);
    if (!p.error && peek(&p) != T_NEWLINE && peek(&p) != T_EOF)
        unexpected(&p);
    if (p.error) {
        // what is left of the line would only be taken for commands
        if (!p.have || p.tok != T_NEWLINE)
            input_skip_line(in);
        return -1;
    }
    *out = n;
    return 1;
}

long command_extent(const char *text)
{
    struct input *in = input_string(text);
    struct parser p = { .in = in, .a = arena_new() };

    in->no_aliases = 1;
    long length = -1;
    int line = sh.line;

    parse_list(&p, 0);
    if (!p.error && peek(&p) == T_RPAREN)
        length = (long)in->pos - 1;
    else if (!p.error)
        complain("syntax error: a $( with no ) to end it");
    sh.line = line;
    arena_free(p.a);
    input_free(in);
    return length;
}

// ---- back to text

struct pending_docs {
    const struct redir *doc[HEREDOCS_MAX];
    int count;
};

// The end of a line, after which come the lines of the here-documents the line asked for.
static void newline(struct buf *o, struct pending_docs *docs)
{
    buf_putc(o, '\n');
    for (int i = 0; i < docs->count; i++) {
        buf_puts(o, docs->doc[i]->body);
        buf_puts(o, docs->doc[i]->delimiter);
        buf_putc(o, '\n');
    }
    docs->count = 0;
}

static void put_words(const struct word *w, struct buf *o, const char *between)
{
    for (; w; w = w->next) {
        buf_puts(o, w->text);
        if (w->next)
            buf_puts(o, between);
    }
}

static void put_redirs(const struct redir *r, struct buf *o, struct pending_docs *docs)
{
    static const char *const ops[] = { "<", ">", ">>", ">|", "<>", "<&", ">&", "<<" };

    for (; r; r = r->next) {
        int reads = r->op == R_IN || r->op == R_RDWR || r->op == R_DUP_IN || r->op == R_HERE;
        int to_file = r->op != R_DUP_IN && r->op != R_DUP_OUT && r->op != R_HERE;

        // as it is usually written, since the text is also what the user is shown of a job
        buf_putc(o, ' ');
        if (r->fd != (reads ? 0 : 1))
            buf_printf(o, "%d", r->fd);
        buf_puts(o, ops[r->op]);
        if (to_file)
            buf_putc(o, ' ');
        if (r->op != R_HERE) {
            buf_puts(o, r->target->text);
        } else {
            // leading tabs have been dropped already, so the plain form says it all
            if (r->literal)
                quote(o, r->delimiter);
            else
                buf_puts(o, r->delimiter);
            if (docs->count < HEREDOCS_MAX)
                docs->doc[docs->count++] = r;
        }
    }
}

static void put(const struct node *n, struct buf *o, struct pending_docs *docs)
{
    if (!n)
        return;
    switch (n->kind) {
    case N_SIMPLE:
        put_words(n->assigns, o, " ");
        if (n->assigns && n->words)
            buf_putc(o, ' ');
        put_words(n->words, o, " ");
        break;
    case N_PIPE:
        put(n->left, o, docs);
        buf_puts(o, " | ");
        put(n->right, o, docs);
        break;
    case N_NOT:
        buf_puts(o, "! ");
        put(n->left, o, docs);
        break;
    case N_AND:
    case N_OR:
        put(n->left, o, docs);
        buf_puts(o, n->kind == N_AND ? " && " : " || ");
        put(n->right, o, docs);
        break;
    case N_SEQ:
        put(n->left, o, docs);
        newline(o, docs);
        put(n->right, o, docs);
        break;
    case N_BG:
        put(n->left, o, docs);
        buf_puts(o, " &");
        break;
    case N_GROUP:
        buf_puts(o, "{ ");
        put(n->left, o, docs);
        newline(o, docs);
        buf_puts(o, "}");
        break;
    case N_SUBSHELL:
        buf_puts(o, "( ");
        put(n->left, o, docs);
        newline(o, docs);
        buf_puts(o, ")");
        break;
    case N_IF:
        buf_puts(o, "if ");
        put(n->left, o, docs);
        newline(o, docs);
        buf_puts(o, "then ");
        put(n->right, o, docs);
        newline(o, docs);
        if (n->third) {
            buf_puts(o, "else ");
            put(n->third, o, docs);
            newline(o, docs);
        }
        buf_puts(o, "fi");
        break;
    case N_WHILE:
    case N_UNTIL:
        buf_puts(o, n->kind == N_WHILE ? "while " : "until ");
        put(n->left, o, docs);
        newline(o, docs);
        buf_puts(o, "do ");
        put(n->right, o, docs);
        newline(o, docs);
        buf_puts(o, "done");
        break;
    case N_FOR:
        buf_printf(o, "for %s", n->name);
        if (n->has_in) {
            buf_puts(o, " in ");
            put_words(n->words, o, " ");
        }
        newline(o, docs);
        buf_puts(o, "do ");
        put(n->left, o, docs);
        newline(o, docs);
        buf_puts(o, "done");
        break;
    case N_CASE:
        buf_puts(o, "case ");
        put_words(n->words, o, " ");
        buf_puts(o, " in");
        newline(o, docs);
        for (const struct case_item *item = n->cases; item; item = item->next) {
            buf_putc(o, '(');
            put_words(item->patterns, o, "|");
            buf_puts(o, ") ");
            put(item->body, o, docs);
            newline(o, docs);
            buf_puts(o, ";;");
            newline(o, docs);
        }
        buf_puts(o, "esac");
        break;
    case N_FUNC:
        buf_printf(o, "%s() ", n->name);
        put(n->left, o, docs);
        break;
    }
    put_redirs(n->redirs, o, docs);
}

void unparse_expanded(const struct node *n, char **argv, struct buf *out)
{
    struct pending_docs docs = { .count = 0 };

    buf_reset(out);
    put_words(n->assigns, out, " ");
    for (; *argv; argv++) {
        if (out->len)
            buf_putc(out, ' ');
        quote(out, *argv);
    }
    put_redirs(n->redirs, out, &docs);
    if (docs.count)
        newline(out, &docs);
}

void unparse(const struct node *n, struct buf *out)
{
    struct pending_docs docs = { .count = 0 };

    buf_reset(out);
    put(n, out, &docs);
    if (docs.count)
        newline(out, &docs);
}
