// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#define APPEARANCE "com.apple.Appearance-Settings.extension"

typedef struct {
    Node bundle, title, hidden, context;
    usize ordinal;
    int portable, probe, embedded;
} Pane;

typedef struct {
    const char *title, *keywords, *englishTitle, *englishKeywords;
    char identifier[1024], domain[1024];
} Term;

static int emit(Pane *pane, Term *term);

static int allowed(Node item, int portable) {
    return !flag(item, portable ? "desktopOnly" : "portableOnly") && !flag(item, "hidden");
}

static int offered(Node attrs, Node choice, int portable) {
    if (!attrs || !allowed(attrs, portable) || !allowed(choice, portable)) return 0;
    if (!choice && (field(attrs, "representations") || flag(attrs, "providesAvailabilityCheck"))) return 0;
    return choice || !flag(attrs, "hasPersonalities") || field(attrs, "scenes");
}

static int ownedItem(Node identifier, Node marker) {
    const char *uid = string(identifier), *tag = string(marker);
    return uid && tag && strchr(uid, '*') && !strcmp(uid, tag);
}

static int identify(Term *term, const char *bundle, const char *anchor, usize ordinal, int embedded) {
    if (!bundle || !*bundle || strchr(bundle, '*')) return 0;
    int n;
    if (anchor) {
        if (!*anchor || strchr(anchor, '*')) return 0;
        n = snprintf(term->identifier, sizeof term->identifier, "%s*%s*%s%lu",
                     bundle, anchor, embedded ? "title*" : "", ordinal);
    } else {
        n = snprintf(term->identifier, sizeof term->identifier, "%s*title", bundle);
    }
    if (n <= 0 || (usize)n >= sizeof term->identifier) return 0;
    for (int i = 0; i <= n; i++)
        term->domain[i] = term->identifier[i] == '*' ? '.' : term->identifier[i];
    return 1;
}

// Reserve ordinals even for hidden rows so language or hardware changes don't shift IDs.
static int parseGroup(Pane *pane, Node key, Node group, Node translation) {
    const char *anchor = string(key), *bundle = string(pane->bundle);
    Node rows = field(group, "localizableStrings");
    Node local = field(translation, "localizableStrings");
    if (!anchor || !bundle || (rows && !isArray(rows))) return 0;
    int visible = !contains(pane->hidden, key) && allowed(group, pane->portable)
                  && allowed(translation, pane->portable);
    for (usize i = 0; i < count(rows); i++, pane->ordinal++) {
        if (!visible || (pane->probe && (strcmp(bundle, APPEARANCE) || strcmp(anchor, "Main") || i))) continue;
        Node row = element(rows, i), other = element(local, i);
        if (!allowed(row, pane->portable) || !allowed(other, pane->portable)) continue;
        Term term;
        term.englishTitle = string(field(row, "title"));
        term.englishKeywords = string(field(row, "index"));
        if (!term.englishTitle || !*term.englishTitle || !term.englishKeywords) return 0;
        term.title = string(field(other, "title"));
        term.keywords = string(field(other, "index"));
        if (!term.title || !*term.title) term.title = term.englishTitle;
        if (!term.keywords) term.keywords = term.englishKeywords;
        int title = !pane->embedded && string(pane->title) && !strcmp(term.englishTitle, string(pane->title));
        if (!identify(&term, bundle, anchor, pane->ordinal, title) || !emit(pane, &term)) return 0;
        pane->embedded |= title;
    }
    return 1;
}

static int paneTitle(Pane *pane, Node label) {
    if (pane->probe || pane->embedded || !string(pane->title)) return 1;
    Term term = { .title = string(label) ?: string(pane->title), .englishTitle = string(pane->title),
                  .keywords = "", .englishKeywords = "" };
    return identify(&term, string(pane->bundle), 0, 0, 0) && emit(pane, &term);
}
