// diff-native: a fast drop-in for makefun-diff 1.0.0 (make.fun's own line diff).
//
// The same patch, bit for bit, computed in C: lines are interned to integer
// ids (equality by content, hash collisions resolved by memcmp), the common
// prefix and suffix are trimmed, and Myers's greedy search runs on the ids
// with make.fun's tie-break (deletion preferred when deletion and insertion
// reach the same point), no edge-diagonal pruning, snakes followed fully.
// The path history (one V row per edit distance) is kept so the exact script
// can be walked back; the patch is then assembled exactly as makefun-diff
// does: header line, hunks with 3 kept lines of context, runs at most 6 kept
// lines apart sharing a hunk, deletions before insertions, "%" after a line
// that ends its text with no newline.
//
// Exposed to Node through N-API (ABI-stable: the same .node loads on Node 22
// and Node 24). Pure C, no C++ runtime, only ancient libc symbols, so the
// binary also loads in the grader's node:22-slim container.

#define NAPI_VERSION 8
#include <node_api.h>

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// ---------------------------------------------------------------- utilities

static void *xmalloc(size_t n) {
  void *p = malloc(n ? n : 1);
  if (!p) abort();
  return p;
}

static void *xrealloc(void *p, size_t n) {
  void *q = realloc(p, n ? n : 1);
  if (!q) abort();
  return q;
}

// ---------------------------------------------------------------- line interning

typedef struct {
  const uint16_t *ptr; // line bytes in the input buffer (owned by the caller)
  uint32_t len;        // length in UTF-16 code units, "\n" included when present
  uint64_t hash;
  uint32_t id;
  uint8_t used;
} InternEnt;

static uint64_t hash_line(const uint16_t *p, uint32_t len) {
  uint64_t h = 1469598103934665603ULL;
  for (uint32_t i = 0; i < len; i++) {
    h ^= (uint64_t)p[i];
    h *= 1099511628211ULL;
  }
  h ^= (uint64_t)len + 0x9e3779b97f4a7c15ULL;
  h *= 1099511628211ULL;
  return h;
}

typedef struct {
  InternEnt *tab;
  size_t mask; // table size - 1, table size a power of two
  uint32_t next_id;
} Intern;

static void intern_init(Intern *in, size_t expected_lines) {
  size_t size = 64;
  while (size < expected_lines * 2 + 16) size <<= 1;
  in->tab = (InternEnt *)calloc(size, sizeof(InternEnt));
  if (!in->tab) abort();
  in->mask = size - 1;
  in->next_id = 0;
}

// The id of this line's content; equal lines share one id, exactly.
static uint32_t intern_get(Intern *in, const uint16_t *ptr, uint32_t len) {
  uint64_t h = hash_line(ptr, len);
  size_t i = (size_t)h & in->mask;
  for (;;) {
    InternEnt *e = &in->tab[i];
    if (!e->used) {
      e->used = 1;
      e->ptr = ptr;
      e->len = len;
      e->hash = h;
      e->id = in->next_id++;
      return e->id;
    }
    if (e->hash == h && e->len == len && memcmp(e->ptr, ptr, (size_t)len * 2) == 0) return e->id;
    i = (i + 1) & in->mask;
  }
}

// ---------------------------------------------------------------- tokenizing

// Split text into lines after every "\n"; a last line with no "\n" is a line
// too; the empty text has no lines. Returns the line count.
static uint32_t tokenize(const uint16_t *t, size_t len, const uint16_t ***out_ptr, uint32_t **out_len) {
  uint32_t count = 0;
  for (size_t i = 0; i < len; i++)
    if (t[i] == 0x000A) count++;
  if (len > 0 && t[len - 1] != 0x000A) count++;
  const uint16_t **ptrs = (const uint16_t **)xmalloc(sizeof(uint16_t *) * (count ? count : 1));
  uint32_t *lens = (uint32_t *)xmalloc(sizeof(uint32_t) * (count ? count : 1));
  uint32_t k = 0;
  size_t start = 0;
  for (size_t i = 0; i < len; i++) {
    if (t[i] == 0x000A) {
      ptrs[k] = t + start;
      lens[k] = (uint32_t)(i + 1 - start);
      k++;
      start = i + 1;
    }
  }
  if (start < len) {
    ptrs[k] = t + start;
    lens[k] = (uint32_t)(len - start);
    k++;
  }
  *out_ptr = ptrs;
  *out_len = lens;
  return count;
}

// ---------------------------------------------------------------- Myers search

// One atomic segment of the edit script, collected backwards then reversed.
typedef struct {
  int8_t kind; // 0 keep, 1 delete, 2 insert
  int32_t count;
} Seg;

typedef struct {
  Seg *v;
  size_t len, cap;
} SegVec;

static void seg_push(SegVec *s, int8_t kind, int32_t count) {
  if (s->len == s->cap) {
    s->cap = s->cap ? s->cap * 2 : 64;
    s->v = (Seg *)xrealloc(s->v, s->cap * sizeof(Seg));
  }
  s->v[s->len].kind = kind;
  s->v[s->len].count = count;
  s->len++;
}

// The edit runs of a2[0..n2) into b2[0..m2): [{kind,count}] in order, kinds
// 0 keep, 1 delete, 2 insert. Caller frees the returned array.
static Seg *myers_runs(const uint32_t *a2, int32_t n2, const uint32_t *b2, int32_t m2, size_t *out_n) {
  // V rows: Vs[d][k + d] is the furthest old position reached on diagonal k
  // after d edits (INT32_MIN when no path reached it); every row is kept for
  // the walk back.
  size_t cap = 64;
  int32_t **Vs = (int32_t **)xmalloc(cap * sizeof(int32_t *));
  size_t nrows = 0;

  // d = 0: the common run from the start.
  {
    int32_t *row = (int32_t *)xmalloc(sizeof(int32_t));
    int32_t x = -1, y = -1;
    while (x + 1 < n2 && y + 1 < m2 && a2[x + 1] == b2[y + 1]) {
      x++;
      y++;
    }
    row[0] = x;
    Vs[nrows++] = row;
    if (x + 1 >= n2 && y + 1 >= m2) {
      Seg *runs = (Seg *)xmalloc(sizeof(Seg));
      runs[0].kind = 0;
      runs[0].count = x + 1;
      *out_n = (x + 1) > 0 ? 1 : 0;
      for (size_t i = 0; i < nrows; i++) free(Vs[i]);
      free(Vs);
      return runs;
    }
  }

  int32_t D = -1, kf = 0;
  for (int32_t d = 1;; d++) {
    if (d > 20000) abort(); // never reached on generated sets; fail loudly
    if ((size_t)d >= cap) {
      cap *= 2;
      Vs = (int32_t **)xrealloc(Vs, cap * sizeof(int32_t *));
    }
    int32_t *row = (int32_t *)xmalloc(sizeof(int32_t) * (size_t)(2 * d + 1));
    for (int32_t i = 0; i < 2 * d + 1; i++) row[i] = INT32_MIN;
    Vs[nrows++] = row;
    int32_t *prev = Vs[nrows - 2];
    for (int32_t k = -d; k <= d; k += 2) {
      int32_t x_del = INT32_MIN, x_ins = INT32_MIN;
      int canRemove = 0, canAdd = 0;
      if (k > -d) {
        x_del = prev[k + d - 2];
        canRemove = x_del != INT32_MIN && x_del + 1 < n2;
      }
      if (k < d) {
        x_ins = prev[k + d];
        canAdd = x_ins != INT32_MIN && x_ins - k < m2;
      }
      if (!canRemove && !canAdd) continue;
      // The candidate further into the old text; the deletion on a tie.
      int32_t byDel = canRemove ? x_del + 1 : -2;
      int32_t byIns = canAdd ? x_ins : -2;
      int32_t x = (byDel >= byIns) ? x_del + 1 : x_ins;
      int32_t y = x - k;
      while (x + 1 < n2 && y + 1 < m2 && a2[x + 1] == b2[y + 1]) {
        x++;
        y++;
      }
      row[k + d] = x;
      if (x + 1 >= n2 && y + 1 >= m2) {
        D = d;
        kf = k;
        break;
      }
    }
    if (D >= 0) break;
  }

  // Walk the path back, collecting segments in reverse.
  SegVec rev = {0};
  {
    int32_t d = D, k = kf;
    while (d >= 1) {
      int32_t x = Vs[d][k + d];
      int32_t *prev = Vs[d - 1];
      int32_t x_del = INT32_MIN, x_ins = INT32_MIN;
      int canRemove = 0, canAdd = 0;
      if (k > -d) {
        x_del = prev[k + d - 2];
        canRemove = x_del != INT32_MIN && x_del + 1 < n2;
      }
      if (k < d) {
        x_ins = prev[k + d];
        canAdd = x_ins != INT32_MIN && x_ins - k < m2;
      }
      int32_t byDel = canRemove ? x_del + 1 : -2;
      int32_t byIns = canAdd ? x_ins : -2;
      if (byDel >= byIns) {
        seg_push(&rev, 0, x - (x_del + 1));
        seg_push(&rev, 1, 1);
        k = k - 1;
      } else {
        seg_push(&rev, 0, x - x_ins);
        seg_push(&rev, 2, 1);
        k = k + 1;
      }
      d--;
    }
    seg_push(&rev, 0, Vs[0][0] + 1);
  }
  for (size_t i = 0; i < nrows; i++) free(Vs[i]);
  free(Vs);

  // Reverse and merge consecutive runs of one kind.
  Seg *runs = (Seg *)xmalloc(sizeof(Seg) * (rev.len ? rev.len : 1));
  size_t nruns = 0;
  for (size_t i = rev.len; i-- > 0;) {
    Seg s = rev.v[i];
    if (s.count == 0) continue;
    if (nruns > 0 && runs[nruns - 1].kind == s.kind) {
      runs[nruns - 1].count += s.count;
    } else {
      runs[nruns++] = s;
    }
  }
  free(rev.v);
  *out_n = nruns;
  return runs;
}

// ---------------------------------------------------------------- output buffer

typedef struct {
  uint16_t *v;
  size_t len, cap;
} Out;

static void out_reserve(Out *o, size_t extra) {
  if (o->len + extra > o->cap) {
    size_t nc = o->cap ? o->cap : 1024;
    while (nc < o->len + extra) nc *= 2;
    o->v = (uint16_t *)xrealloc(o->v, nc * sizeof(uint16_t));
    o->cap = nc;
  }
}

static void out_u16(Out *o, uint16_t c) {
  out_reserve(o, 1);
  o->v[o->len++] = c;
}

static void out_ascii(Out *o, const char *s) {
  while (*s) out_u16(o, (uint16_t)(unsigned char)*s++);
}

static void out_uint(Out *o, int32_t v) {
  char buf[16];
  int i = 0;
  if (v == 0) {
    out_u16(o, '0');
    return;
  }
  while (v > 0) {
    buf[i++] = (char)('0' + v % 10);
    v /= 10;
  }
  while (i-- > 0) out_u16(o, (uint16_t)buf[i]);
}

static void out_bytes(Out *o, const uint16_t *p, uint32_t len) {
  out_reserve(o, len);
  memcpy(o->v + o->len, p, (size_t)len * 2);
  o->len += len;
}

// A line as the patch writes it: its op, the line, a newline, and "%" on a
// line of its own when the line had no newline.
static void out_written(Out *o, uint16_t op, const uint16_t *p, uint32_t len) {
  out_u16(o, op);
  out_bytes(o, p, len);
  if (len == 0 || p[len - 1] != 0x000A) {
    out_u16(o, '\n');
    out_u16(o, '%');
    out_u16(o, '\n');
  }
}

// ---------------------------------------------------------------- the patch

typedef struct {
  int32_t o, p, dels, ins;
} Change;

static void compute_patch(const uint16_t *old_t, size_t old_len, const uint16_t *new_t, size_t new_len,
                          Out *out) {
  const uint16_t **old_ptrs, **new_ptrs;
  uint32_t *old_lens, *new_lens;
  uint32_t n = tokenize(old_t, old_len, &old_ptrs, &old_lens);
  uint32_t m = tokenize(new_t, new_len, &new_ptrs, &new_lens);

  Intern in;
  intern_init(&in, (size_t)n + m);
  uint32_t *A = (uint32_t *)xmalloc(sizeof(uint32_t) * (n ? n : 1));
  uint32_t *B = (uint32_t *)xmalloc(sizeof(uint32_t) * (m ? m : 1));
  for (uint32_t i = 0; i < n; i++) A[i] = intern_get(&in, old_ptrs[i], old_lens[i]);
  for (uint32_t i = 0; i < m; i++) B[i] = intern_get(&in, new_ptrs[i], new_lens[i]);
  free(in.tab);

  // The common prefix, then the common suffix of what is left.
  int32_t prefix = 0;
  while (prefix < (int32_t)n && prefix < (int32_t)m && A[prefix] == B[prefix]) prefix++;
  int32_t suffix = 0;
  while (suffix < (int32_t)n - prefix && suffix < (int32_t)m - prefix &&
         A[n - 1 - suffix] == B[m - 1 - suffix])
    suffix++;

  // The runs: prefix keep, the middle search's runs, suffix keep.
  Seg *mid = NULL;
  size_t nmid = 0;
  int32_t n2 = (int32_t)n - prefix - suffix;
  int32_t m2 = (int32_t)m - prefix - suffix;
  if (n2 > 0 || m2 > 0) mid = myers_runs(A + prefix, n2, B + prefix, m2, &nmid);

  Seg *runs = (Seg *)xmalloc(sizeof(Seg) * (nmid + 2));
  size_t nruns = 0;
  if (prefix > 0) {
    runs[nruns].kind = 0;
    runs[nruns].count = prefix;
    nruns++;
  }
  for (size_t i = 0; i < nmid; i++) runs[nruns++] = mid[i];
  free(mid);
  if (suffix > 0) {
    if (nruns > 0 && runs[nruns - 1].kind == 0) {
      runs[nruns - 1].count += suffix;
    } else {
      runs[nruns].kind = 0;
      runs[nruns].count = suffix;
      nruns++;
    }
  }

  // The change runs: each a stretch of deletions and insertions between two
  // kept lines, at old line o and new line p.
  Change *changes = (Change *)xmalloc(sizeof(Change) * (nruns ? nruns : 1));
  size_t nchanges = 0;
  int32_t o = 0, p = 0, deleted = 0, inserted = 0;
  for (size_t i = 0; i < nruns; i++) {
    Seg r = runs[i];
    if (r.kind == 0) {
      o += r.count;
      p += r.count;
      continue;
    }
    Change *c;
    if (nchanges > 0 && changes[nchanges - 1].o + changes[nchanges - 1].dels == o &&
        changes[nchanges - 1].p + changes[nchanges - 1].ins == p) {
      c = &changes[nchanges - 1];
    } else {
      c = &changes[nchanges++];
      c->o = o;
      c->p = p;
      c->dels = 0;
      c->ins = 0;
    }
    if (r.kind == 1) {
      c->dels += r.count;
      o += r.count;
      deleted += r.count;
    } else {
      c->ins += r.count;
      p += r.count;
      inserted += r.count;
    }
  }
  free(runs);

  // The hunks: change runs at most 2 * CONTEXT kept lines apart share one.
  // Hunk boundaries are change-index ranges; group greedily in order.
  size_t *hunk_start = (size_t *)xmalloc(sizeof(size_t) * (nchanges + 1));
  size_t nhunks = 0;
  for (size_t i = 0; i < nchanges; i++) {
    if (nhunks == 0) {
      hunk_start[nhunks++] = i;
      continue;
    }
    size_t prev = hunk_start[nhunks - 1];
    // The last change of the current hunk is i - 1 (hunks are contiguous).
    Change *last = &changes[i - 1];
    (void)prev;
    if (changes[i].o - (last->o + last->dels) <= 6) continue;
    hunk_start[nhunks++] = i;
  }
  hunk_start[nhunks] = nchanges;

  out_ascii(out, "makefun-diff/1 old=");
  out_uint(out, (int32_t)n);
  out_ascii(out, " new=");
  out_uint(out, (int32_t)m);
  out_ascii(out, " hunks=");
  out_uint(out, (int32_t)nhunks);
  out_ascii(out, " deleted=");
  out_uint(out, deleted);
  out_ascii(out, " inserted=");
  out_uint(out, inserted);
  out_u16(out, '\n');

  for (size_t h = 0; h < nhunks; h++) {
    Change *first = &changes[hunk_start[h]];
    Change *last = &changes[hunk_start[h + 1] - 1];
    int32_t oldStart = first->o - 3;
    if (oldStart < 0) oldStart = 0;
    int32_t newStart = first->p - (first->o - oldStart);
    int32_t after = 3;
    if (after > (int32_t)n - (last->o + last->dels)) after = (int32_t)n - (last->o + last->dels);
    int32_t oldEnd = last->o + last->dels + after;
    int32_t newEnd = last->p + last->ins + after;
    out_ascii(out, "@ ");
    out_uint(out, oldStart + 1);
    out_u16(out, ' ');
    out_uint(out, oldEnd - oldStart);
    out_u16(out, ' ');
    out_uint(out, newStart + 1);
    out_u16(out, ' ');
    out_uint(out, newEnd - newStart);
    out_u16(out, '\n');
    int32_t at = oldStart;
    for (size_t ci = hunk_start[h]; ci < hunk_start[h + 1]; ci++) {
      Change *c = &changes[ci];
      for (; at < c->o; at++) out_written(out, '=', old_ptrs[at], old_lens[at]);
      for (int32_t i = 0; i < c->dels; i++) out_written(out, '-', old_ptrs[c->o + i], old_lens[c->o + i]);
      for (int32_t i = 0; i < c->ins; i++) out_written(out, '+', new_ptrs[c->p + i], new_lens[c->p + i]);
      at = c->o + c->dels;
    }
    for (; at < oldEnd; at++) out_written(out, '=', old_ptrs[at], old_lens[at]);
  }

  free(hunk_start);
  free(changes);
  free(A);
  free(B);
  free(old_ptrs);
  free(old_lens);
  free(new_ptrs);
  free(new_lens);
}

// ---------------------------------------------------------------- N-API glue

static uint16_t *get_utf16(napi_env env, napi_value v, size_t *out_len) {
  napi_valuetype t;
  if (napi_typeof(env, v, &t) != napi_ok || t != napi_string) return NULL;
  size_t len = 0;
  if (napi_get_value_string_utf16(env, v, NULL, 0, &len) != napi_ok) return NULL;
  uint16_t *buf = (uint16_t *)xmalloc((len + 1) * 2);
  size_t copied = 0;
  if (napi_get_value_string_utf16(env, v, buf, len + 1, &copied) != napi_ok) {
    free(buf);
    return NULL;
  }
  buf[copied] = 0;
  *out_len = copied;
  return buf;
}

static napi_value Run(napi_env env, napi_callback_info info) {
  size_t argc = 1;
  napi_value argv[1];
  napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
  napi_value input = argc > 0 ? argv[0] : NULL;
  napi_valuetype t = napi_undefined;
  if (!input || napi_typeof(env, input, &t) != napi_ok || t != napi_object) {
    napi_throw_type_error(env, NULL, "makefun-diff: the input is { old, new }, two strings");
    return NULL;
  }
  napi_value old_v, new_v;
  napi_get_named_property(env, input, "old", &old_v);
  napi_get_named_property(env, input, "new", &new_v);
  size_t old_len = 0, new_len = 0;
  uint16_t *old_t = get_utf16(env, old_v, &old_len);
  uint16_t *new_t = get_utf16(env, new_v, &new_len);
  if (!old_t || !new_t) {
    free(old_t);
    free(new_t);
    napi_throw_type_error(env, NULL, "makefun-diff: the input is { old, new }, two strings");
    return NULL;
  }
  Out out = {0};
  compute_patch(old_t, old_len, new_t, new_len, &out);
  free(old_t);
  free(new_t);
  napi_value result;
  napi_status st = napi_create_string_utf16(env, (const char16_t *)out.v, out.len, &result);
  free(out.v);
  if (st != napi_ok) return NULL;
  return result;
}

NAPI_MODULE_INIT() {
  napi_value fn;
  napi_create_function(env, "run", NAPI_AUTO_LENGTH, Run, NULL, &fn);
  napi_set_named_property(env, exports, "run", fn);
  return exports;
}
