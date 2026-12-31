// SPDX-License-Identifier: GPL-3.0-or-later
// Supply plistlib's dictionaries and arrays to the guest parser.
#include <Python.h>

typedef PyObject *Node;
typedef unsigned long usize;
static Node field(Node dict, const char *key) {
    return dict && PyDict_Check(dict) ? PyDict_GetItemString(dict, key) : NULL;
}
static const char *string(Node value) {
    return value && PyUnicode_Check(value) ? PyUnicode_AsUTF8(value) : NULL;
}
static int flag(Node dict, const char *key) { return field(dict, key) == Py_True; }
static int isArray(Node value) { return value && PyList_Check(value); }
static int contains(Node array, Node key) { return isArray(array) && PySequence_Contains(array, key); }
static usize count(Node array) { return isArray(array) ? (usize)PyList_Size(array) : 0; }
static Node element(Node array, usize i) { return i < count(array) ? PyList_GetItem(array, i) : NULL; }

#include "../guest/settings-donor/terms.h"

static int emit(Pane *pane, Term *term) {
    Node entry = Py_BuildValue("(ssss)", term->identifier, term->domain, term->title, term->keywords);
    if (!entry) return 0;
    int result = PyList_Append(pane->context, entry);
    Py_DECREF(entry);
    return result == 0;
}

Node parse(Node input) {
    Node groups = field(input, "english"), local = field(input, "local");
    Node choice = field(input, "choice");
    Pane pane = { .bundle = field(input, "bundle"), .context = PyList_New(0), .title = field(input, "title"),
                  .hidden = field(choice, "hiddenSearchAnchors"), .portable = flag(input, "portable"),
                  .probe = flag(input, "probe") };
    if (!offered(field(input, "attrs"), choice, pane.portable)) return pane.context;
    Node keys = PyDict_Keys(groups);
    PyList_Sort(keys);
    int ok = 1;
    for (usize i = 0; ok && i < count(keys); i++) {
        Node key = element(keys, i);
        ok = parseGroup(&pane, key, field(groups, string(key)), field(local, string(key)));
    }
    Py_DECREF(keys);
    if (ok && paneTitle(&pane, pane.title)) return pane.context;
    Py_DECREF(pane.context);
    Py_RETURN_NONE;
}

int owned(Node identifier, Node marker) {
    return ownedItem(identifier, marker);
}
