/**
 * tc_token.c - Token names and keyword lookup. See tc_token.h.
 */

#include "tc_token.h"

#include <string.h>

const char *tc_token_kind_name(tc_token_kind kind) {
    switch (kind) {
        case TC_TOK_EOF:        return "EOF";
        case TC_TOK_ERROR:      return "ERROR";
        case TC_TOK_IDENT:      return "IDENT";
        case TC_TOK_WILDCARD:   return "WILDCARD";
        case TC_TOK_INT:        return "INT";
        case TC_TOK_FLOAT:      return "FLOAT";
        case TC_TOK_DOUBLE:     return "DOUBLE";
        case TC_TOK_STR:        return "STR";
        case TC_TOK_BINSTR:     return "BINSTR";
        case TC_TOK_LPAREN:     return "(";
        case TC_TOK_RPAREN:     return ")";
        case TC_TOK_LBRACKET:   return "[";
        case TC_TOK_RBRACKET:   return "]";
        case TC_TOK_LBRACE:     return "{";
        case TC_TOK_RBRACE:     return "}";
        case TC_TOK_COMMA:      return ",";
        case TC_TOK_COLON:      return ":";
        case TC_TOK_SEMICOLON:  return ";";
        case TC_TOK_DOT:        return ".";
        case TC_TOK_ELLIPSIS:   return "...";
        case TC_TOK_ARROW:      return "->";
        case TC_TOK_FATARROW:   return "=>";
        case TC_TOK_PLUS:       return "+";
        case TC_TOK_MINUS:      return "-";
        case TC_TOK_STAR:       return "*";
        case TC_TOK_SLASH:      return "/";
        case TC_TOK_PERCENT:    return "%";
        case TC_TOK_INC:        return "++";
        case TC_TOK_DEC:        return "--";
        case TC_TOK_ASSIGN:     return "=";
        case TC_TOK_REBIND:     return ":=";
        case TC_TOK_PLUS_ASSIGN:    return "+=";
        case TC_TOK_MINUS_ASSIGN:   return "-=";
        case TC_TOK_STAR_ASSIGN:    return "*=";
        case TC_TOK_SLASH_ASSIGN:   return "/=";
        case TC_TOK_PERCENT_ASSIGN: return "%=";
        case TC_TOK_AMP_ASSIGN:     return "&=";
        case TC_TOK_PIPE_ASSIGN:    return "|=";
        case TC_TOK_CARET_ASSIGN:   return "^=";
        case TC_TOK_SHL_ASSIGN:     return "<<=";
        case TC_TOK_SHR_ASSIGN:     return ">>=";
        case TC_TOK_EQ:         return "==";
        case TC_TOK_NE:         return "!=";
        case TC_TOK_LT:         return "<";
        case TC_TOK_GT:         return ">";
        case TC_TOK_LE:         return "<=";
        case TC_TOK_GE:         return ">=";
        case TC_TOK_AMP:        return "&";
        case TC_TOK_PIPE:       return "|";
        case TC_TOK_CARET:      return "^";
        case TC_TOK_TILDE:      return "~";
        case TC_TOK_BANG:       return "!";
        case TC_TOK_ANDAND:     return "&&";
        case TC_TOK_OROR:       return "||";
        case TC_TOK_COALESCE:   return "??";
        case TC_TOK_SHL:        return "<<";
        case TC_TOK_GENOPEN:    return "<gen";
        case TC_TOK_QUESTION:   return "?";
        case TC_TOK_QDOT:       return "?.";
        case TC_TOK_HASH:       return "#";
        case TC_TOK_AT:         return "@";
#define X(name, str) case TC_KW_##name: return "kw:" str;
        TC_KEYWORDS(X)
#undef X
        default:                return "?";
    }
}

tc_token_kind tc_keyword_lookup(const char *s, size_t n) {
    if (n == 4 && memcmp(s, "from", 4) == 0) return TC_TOK_IDENT;
#define X(name, str)                                            \
    if (n == sizeof(str) - 1 && memcmp(s, str, n) == 0)         \
        return TC_KW_##name;
    TC_KEYWORDS(X)
#undef X
    return TC_TOK_IDENT;
}
