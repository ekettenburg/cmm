# Collections: List and Dict (built-in)

cmm has two built-in containers plus the dynamic `Data` type (documented with
[JSON](builtin-json.md)). For functional-style helpers over lists see the
[`Arr`](stdlib-Arr.md) standard library.

## List[T]

An ordered, growable sequence. Iterate with `for x in list`.

| Method | Signature | Description |
|--------|-----------|-------------|
| `add` | `(value: T) -> Void` | append |
| `get` | `(i: Int) -> T` | element at `i` — **traps if `i` is out of range** |
| `set` | `(i: Int, value: T) -> Void` | overwrite element `i` |
| `remove` | `(i: Int) -> Void` | remove element `i` |
| `length` | `() -> Int` | element count |
| `contains` | `(value: T) -> Bool` | membership test |
| `clear` | `() -> Void` | empty the list |

```
xs = [10, 20, 30];
xs.add(40);
n = xs.length();        // 4
first = xs.get(0);      // 10
for v in xs {
    Out.line(v);
}
```

Indexing (`get`, and plain `xs[i]`) is an assertion, not a query: the caller
is expected to already know `i` is in range (a loop bound, a prior
`length()` check), so an out-of-range index is a programmer error — it
terminates the program with `index <i> out of range (length <n>)` rather
than silently handing back a placeholder value.

List literals: `[a, b, c]` (empty: `[]`).

## Dict[V]

A string-keyed map.

| Method | Signature | Description |
|--------|-----------|-------------|
| `get` | `(key: String) -> V` | value for `key` — an established key, same spirit as `List.get` |
| `find` | `(key: String) -> V?` | value for `key`, or absent — the genuine "might not be there" lookup |
| `set` | `(key: String, value: V) -> Void` | insert / update |
| `has` | `(key: String) -> Bool` | key present |
| `remove` | `(key: String) -> Void` | delete a key |
| `keys` | `() -> List[String]` | all keys |
| `length` | `() -> Int` | entry count |

```
m = {"a": 1, "b": 2};
m.set("c", 3);
present = m.has("a");   // true
for k in m.keys() {
    Out.line(k);
}

let v = m.find("d") else {
    Out.line("no 'd'");
    return;
}
Out.line(v);
```

Dict literals: `{"k": v, ...}` (empty: `{}`).

`get` is for a key you already know is there (it just hands back the
underlying value, `empty`-tagged if it happens to be missing — plain
indexing, `m[key]`, is the same lookup); `find` is for a key that might
genuinely not exist, and its `V?` return type forces a `let`/`if (let ...)`
unwrap instead of a value that's silently wrong. `Data.get`/`Data.find` work
the same way for a JSON-decoded field lookup.
