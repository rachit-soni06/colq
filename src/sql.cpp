// A small recursive-descent parser:
//   SELECT * | item [AS name], ...   FROM table
//   [WHERE condition]  [GROUP BY column, ...]  [ORDER BY item [ASC|DESC], ...]  [LIMIT n]  [;]
//   item      : column | COUNT(*) | COUNT|SUM|MIN|MAX|AVG(column)
//   condition : column op literal, combined with NOT, AND, OR (in that order of precedence) and parentheses
#include <algorithm>
#include <charconv>

#include "colq/query.hpp"

namespace colq {
namespace {

struct Token {
    enum Kind { Word, Quoted, String, Number, Symbol, End };
    Kind kind = End;
    std::string text;
};

bool is_digit(char c) { return c >= '0' && c <= '9'; }
bool is_word(char c) {
    return c == '_' || is_digit(c) || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || static_cast<unsigned char>(c) >= 0x80;
}

std::string upper(std::string s) {
    for (char& c : s)
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    return s;
}

std::vector<Token> tokenize(const std::string& s) {
    std::vector<Token> out;
    std::size_t i = 0;
    while (i < s.size()) {
        const char c = s[i];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            ++i;
        } else if (c == '\'' || c == '"') {
            std::string text;
            for (++i;; ++i) {
                if (i >= s.size()) throw Error("SQL: unterminated quote");
                if (s[i] == c) {
                    if (i + 1 < s.size() && s[i + 1] == c) ++i;   // a doubled quote stands for itself
                    else break;
                }
                text += s[i];
            }
            ++i;
            out.push_back({c == '\'' ? Token::String : Token::Quoted, text});
        } else if (is_digit(c) || (c == '.' && i + 1 < s.size() && is_digit(s[i + 1]))) {
            const std::size_t start = i;
            while (i < s.size() && (is_word(s[i]) || s[i] == '.' ||
                                    ((s[i] == '+' || s[i] == '-') && (s[i - 1] == 'e' || s[i - 1] == 'E'))))
                ++i;
            out.push_back({Token::Number, s.substr(start, i - start)});
        } else if (is_word(c)) {
            const std::size_t start = i;
            while (i < s.size() && is_word(s[i])) ++i;
            out.push_back({Token::Word, s.substr(start, i - start)});
        } else {
            std::string sym(1, c);
            const std::string two = s.substr(i, 2);
            if (two == "<=" || two == ">=" || two == "<>" || two == "!=" || two == "==") sym = two;
            static const char* known[] = {"(", ")", ",", "*", ";", "-", "=", "==", "!=", "<>", "<", "<=", ">", ">="};
            if (std::none_of(std::begin(known), std::end(known), [&](const char* k) { return sym == k; }))
                throw Error("SQL: unexpected character '" + sym + "'");
            i += sym.size();
            out.push_back({Token::Symbol, sym});
        }
    }
    out.push_back({Token::End, ""});
    return out;
}

class Parser {
public:
    explicit Parser(const std::string& sql) : tokens_(tokenize(sql)) {}

    Query parse() {
        Query q;
        expect_keyword("SELECT");
        std::vector<Aggregate> items;
        std::vector<std::string> aliases;
        const bool star = symbol("*");
        if (!star) {
            do {
                items.push_back(item());
                aliases.push_back(keyword("AS") ? name() : "");
            } while (symbol(","));
        }
        expect_keyword("FROM");
        name();   // there is only one table per file, so any name will do
        if (keyword("WHERE")) q.where = disjunction(0);
        if (keyword("GROUP")) {
            expect_keyword("BY");
            do q.group_by.push_back(name());
            while (symbol(","));
        }
        if (keyword("ORDER")) {
            expect_keyword("BY");
            do {
                OrderKey key{item(), false};
                // ORDER BY may use a name given with AS
                if (key.expr.fn == AggFn::None)
                    for (std::size_t i = 0; i < aliases.size(); ++i)
                        if (aliases[i] == key.expr.column) {
                            key.expr = items[i];
                            break;
                        }
                if (keyword("DESC")) key.descending = true;
                else keyword("ASC");
                q.order_by.push_back(key);
            } while (symbol(","));
        }
        if (keyword("LIMIT")) {
            std::uint64_t n = 0;
            if (peek().kind != Token::Number || !whole(peek().text, n)) fail("a whole number after LIMIT");
            ++pos_;
            q.limit = n;
        }
        symbol(";");
        if (peek().kind != Token::End) fail("end of query");

        if (star && !q.group_by.empty()) throw Error("SQL: SELECT * cannot be used with GROUP BY");
        const bool has_function = std::any_of(items.begin(), items.end(), [](const Aggregate& a) { return a.fn != AggFn::None; });
        if (has_function || !q.group_by.empty()) {
            q.aggregates = items;
        } else {
            for (const auto& a : items) q.select.push_back(a.column);
        }
        if (std::any_of(aliases.begin(), aliases.end(), [](const std::string& a) { return !a.empty(); }))
            for (std::size_t i = 0; i < items.size(); ++i)
                q.names.push_back(aliases[i].empty() ? default_name(items[i]) : aliases[i]);
        return q;
    }

private:
    std::vector<Token> tokens_;
    std::size_t pos_ = 0;

    static constexpr int kMaxDepth = 200;   // keeps hostile input from overflowing the stack

    const Token& peek() const { return tokens_[pos_]; }

    [[noreturn]] void fail(const std::string& wanted) const {
        throw Error("SQL: expected " + wanted + (peek().kind == Token::End ? " at the end" : " near '" + peek().text + "'"));
    }

    static bool whole(const std::string& s, std::uint64_t& out) {
        auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), out);
        return ec == std::errc() && p == s.data() + s.size();
    }

    static bool reserved(const std::string& word) {
        static const char* words[] = {"SELECT", "FROM", "WHERE", "GROUP", "ORDER", "BY", "LIMIT", "AND", "OR", "NOT", "AS", "ASC", "DESC"};
        const std::string u = upper(word);
        return std::any_of(std::begin(words), std::end(words), [&](const char* w) { return u == w; });
    }

    bool keyword(const char* k) {
        if (peek().kind != Token::Word || upper(peek().text) != k) return false;
        ++pos_;
        return true;
    }
    void expect_keyword(const char* k) {
        if (!keyword(k)) fail(k);
    }
    bool symbol(const char* s) {
        if (peek().kind != Token::Symbol || peek().text != s) return false;
        ++pos_;
        return true;
    }

    // A column or table name. Reserved words must be written in double quotes.
    std::string name() {
        const Token& t = peek();
        if (t.kind != Token::Quoted && (t.kind != Token::Word || reserved(t.text))) fail("a name");
        ++pos_;
        return t.text;
    }

    Aggregate item() {
        const bool call = peek().kind == Token::Word && tokens_[pos_ + 1].kind == Token::Symbol && tokens_[pos_ + 1].text == "(";
        if (!call) return {AggFn::None, name()};
        static const std::pair<const char*, AggFn> fns[] = {
            {"COUNT", AggFn::Count}, {"SUM", AggFn::Sum}, {"MIN", AggFn::Min}, {"MAX", AggFn::Max}, {"AVG", AggFn::Avg}};
        const std::string fn = upper(peek().text);
        const auto it = std::find_if(std::begin(fns), std::end(fns), [&](const auto& f) { return fn == f.first; });
        if (it == std::end(fns)) throw Error("SQL: unknown function " + peek().text);
        pos_ += 2;
        Aggregate a{it->second, ""};
        if (!(a.fn == AggFn::Count && symbol("*"))) a.column = name();
        if (!symbol(")")) fail("')'");
        return a;
    }

    Predicate disjunction(int depth) {
        std::vector<Predicate> parts{conjunction(depth)};
        while (keyword("OR")) parts.push_back(conjunction(depth));
        return parts.size() == 1 ? std::move(parts[0]) : Predicate::any_of(std::move(parts));
    }

    Predicate conjunction(int depth) {
        std::vector<Predicate> parts{negation(depth)};
        while (keyword("AND")) parts.push_back(negation(depth));
        return parts.size() == 1 ? std::move(parts[0]) : Predicate::all_of(std::move(parts));
    }

    Predicate negation(int depth) {
        if (depth > kMaxDepth) throw Error("SQL: condition is nested too deeply");
        if (keyword("NOT")) return Predicate::negate(negation(depth + 1));
        if (symbol("(")) {
            Predicate p = disjunction(depth + 1);
            if (!symbol(")")) fail("')'");
            return p;
        }
        const std::string column = name();
        static const std::pair<const char*, CmpOp> ops[] = {{"=", CmpOp::Eq},  {"==", CmpOp::Eq}, {"!=", CmpOp::Ne},
                                                            {"<>", CmpOp::Ne}, {"<", CmpOp::Lt},  {"<=", CmpOp::Le},
                                                            {">", CmpOp::Gt},  {">=", CmpOp::Ge}};
        for (const auto& [text, op] : ops)
            if (symbol(text)) return Predicate::compare(column, op, literal());
        fail("a comparison operator");
    }

    Value literal() {
        if (peek().kind == Token::String) return tokens_[pos_++].text;
        const bool minus = symbol("-");
        if (peek().kind != Token::Number) fail("a number or a 'string'");
        const std::string text = (minus ? "-" : "") + peek().text;
        const char* end = text.data() + text.size();
        std::int64_t i = 0;
        if (auto [p, ec] = std::from_chars(text.data(), end, i); ec == std::errc() && p == end) {
            ++pos_;
            return i;
        }
        double d = 0;   // decimals, exponents, and integers too large for int64
        if (auto [p, ec] = std::from_chars(text.data(), end, d); ec == std::errc() && p == end) {
            ++pos_;
            return d;
        }
        fail("a number");
    }
};

}  // namespace

Query parse_sql(const std::string& sql) { return Parser(sql).parse(); }

}  // namespace colq
