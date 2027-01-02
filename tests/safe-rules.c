// SPDX-License-Identifier: GPL-2.0-only
#include <assert.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <kotux/Safe.h>
#include "../kernel/safe_rules.inc"

static char rules[KOTUX_SAFE_RULE_BYTES + 1024];
static size_t bytes;
static void add(bool pattern, const char *prefix, const char *suffix) {
    struct kotux_safe_rule r = {pattern, strlen(prefix), strlen(suffix), 0};
    memcpy(rules + bytes, &r, sizeof r);
    memcpy(rules + bytes + sizeof r, prefix, r.prefix);
    memcpy(rules + bytes + sizeof r + r.prefix, suffix, r.suffix);
    bytes += sizeof r + r.prefix + r.suffix;
}
static bool single(bool pattern, const char *prefix, const char *suffix) {
    bytes = 0;
    add(pattern, prefix, suffix);
    return safe_rules_valid(rules, bytes);
}
static bool match(const char *name) { return safe_matches(rules, bytes, name, strlen(name)); }

int main(void) {
    char name[NAME_MAX + 1];
    memset(name, 'x', NAME_MAX);
    name[NAME_MAX] = 0;
    assert(single(false, "x", "") && single(false, name, "") && single(true, name, ""));
    assert(!single(true, name, "y"));
    assert(!single(false, "", "") && !single(true, "", ""));  // all names is a tree
    assert(!single(false, "a", "b"));
    assert(!single(false, "a/b", "") && !single(true, "a", "/b"));
    assert(!single(false, ".", "") && !single(false, "..", "") && single(false, "...", ""));
    assert(!safe_rules_valid(rules, 0));
    assert(single(true, "ab", "c"));
    for (size_t n = 1; n < bytes; n++) assert(!safe_rules_valid(rules, n));
    rules[1] = 0; rules[2] = 1; assert(!safe_rules_valid(rules, bytes)); // bytes left over
    assert(single(true, "ab", "c"));
    rules[0] = 2; assert(!safe_rules_valid(rules, bytes));
    rules[0] = 1; rules[3] = 1; assert(!safe_rules_valid(rules, bytes));
    rules[3] = 0; rules[5] = 0; assert(!safe_rules_valid(rules, bytes));
    for (bytes = 0; bytes <= KOTUX_SAFE_RULE_BYTES;) add(false, name, "");
    assert(!safe_rules_valid(rules, bytes));

    // The table of cases from the design, with every rule in one directory.
    bytes = 0;
    add(false, "creds.json", "");
    add(true, "creds.json.tmp", "");
    add(true, ".auth-", "");
    add(true, "key-", ".pem");
    add(false, "a*b", "");
    add(true, "", ".secret");
    assert(safe_rules_valid(rules, bytes));
    assert(match("creds.json") && match("creds.json.tmp") && match("creds.json.tmp-8b"));
    assert(!match("creds.json.old") && !match(".creds.json.tmp") && !match("Creds.json"));
    assert(match(".auth-") && match(".auth-a4") && !match("auth-a4") && !match(".auth"));
    assert(match("key-.pem") && match("key-1.pem") && !match("key.pem") && !match("key-1.pem2"));
    assert(match("a*b") && !match("axb"));
    assert(match(".secret") && match("x.secret") && !match("secret"));
    assert(!match(".") && !match("..") && !match(""));
    // A pattern must not match with the same bytes twice.
    assert(single(true, "aba", "ba"));
    assert(!match("aba") && !match("abba") && match("ababa"));
    // Nor does a dot pattern take the entries of the directory itself.
    assert(single(true, ".", ""));
    assert(!match(".") && !match("..") && match(".x"));
    puts("PASS protected names, patterns and malformed rules");
}
