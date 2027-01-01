#include <libxml/parser.h>
#include <libxml/tree.h>
#include <stdint.h>
#include <limits.h>
#include <string.h>
#if LIBXML_VERSION < 21300
#error "xml requires libxml2 2.13 or newer (XML_PARSE_NO_XXE)"
#endif

// No recovery, external resource loading, DTDs or global parser options.
void *extcXmlParse(const uint8_t *p, int64_t n) {
    if (!p || n < 1 || n > INT_MAX || memchr(p, 0, (size_t)n)) return NULL;
    int flags = XML_PARSE_NONET | XML_PARSE_NO_XXE | XML_PARSE_NOERROR | XML_PARSE_NOWARNING;
    xmlDocPtr doc = xmlReadMemory((const char *)p, (int)n, NULL, "UTF-8", flags);
    if (!doc) return NULL;
    if (doc->intSubset || doc->extSubset || !xmlDocGetRootElement(doc)) {
        xmlFreeDoc(doc);
        return NULL;
    }
    return doc;
}
void extcXmlFree(void *doc) { xmlFreeDoc(doc); }

static int extcXmlName(const xmlChar *name, const uint8_t *p, size_t n) {
    return (size_t)xmlStrlen(name) == n && !memcmp(name, p, n);
}
// Absolute element path. Select the first intermediate match and the nth
// match at the last component. Namespaced elements never match bare names.
void *extcXmlSelect(void *doc, const uint8_t *p, int64_t n, int64_t nth,
                    const uint8_t *attr, int64_t len, int64_t *size) {
    if (!p || n <= 0 || n > INT_MAX || nth < 0 || len < 0 || len > INT_MAX ||
        (len && !attr)) return NULL;
    xmlNodePtr node = xmlDocGetRootElement(doc);
    for (;;) {
        const uint8_t *sep = memchr(p, '/', (size_t)n);
        size_t span = sep ? (size_t)(sep - p) : (size_t)n;
        if (!span) return NULL;
        while (node) {
            if (!node->ns && extcXmlName(node->name, p, span)) {
                if (sep || nth == 0) break;
                --nth;
            }
            node = xmlNextElementSibling(node);
        }
        if (!node) return NULL;
        if (!sep) break;
        node = xmlFirstElementChild(node);
        p = sep + 1;
        n -= (int64_t)span + 1;
    }
    xmlChar *text = NULL;
    if (!len) text = xmlNodeGetContent(node);
    else for (xmlAttrPtr a = node->properties; a; a = a->next) {
        if (!a->ns && extcXmlName(a->name, attr, (size_t)len)) {
            text = xmlGetNoNsProp(node, a->name);
            break;
        }
    }
    if (text) *size = xmlStrlen(text);
    return text;
}
void extcXmlCopy(const void *p, uint8_t *out, int64_t n) {
    if (n > 0) memcpy(out, p, (size_t)n);
}
void extcXmlRelease(void *p) { xmlFree(p); }
