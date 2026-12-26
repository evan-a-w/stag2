"""Run against either stage of the compiler from the repository root."""
import json
import os
import shutil
from pathlib import Path
import subprocess
import sys
import tempfile

binary = Path(sys.argv[1] if len(sys.argv) > 1 else "_build/stag2").resolve()
command = [binary, "lsp"]
if binary.suffix == ".mjs":
    command.insert(0, Path("bootstrap/node").resolve())
# Exercise inherited nonblocking descriptors, including idle time between requests.
reader, writer = os.pipe()
os.set_blocking(reader, False)
process = subprocess.Popen(command + ["--stdio"], stdin=reader, stdout=subprocess.PIPE)
os.close(reader)
outgoing = os.fdopen(writer, "wb")
diagnostics = {}
sequence = 0


def send(method, params, **extra):
    data = json.dumps(dict(jsonrpc="2.0", method=method, params=params, **extra),
                      ensure_ascii=False, indent=1).encode()
    outgoing.write(f"Content-Length: {len(data)}\r\n\r\n".encode() + data)
    outgoing.flush()


def request(method, **params):
    global sequence
    sequence += 1
    send(method, params, id=sequence)
    while True:
        header = process.stdout.readline()
        assert header.startswith(b"Content-Length: "), header
        assert process.stdout.readline() == b"\r\n"
        msg = json.loads(process.stdout.read(int(header.split(b":")[1])))
        assert msg["jsonrpc"] == "2.0"
        if "id" in msg:
            assert msg["id"] == sequence and "error" not in msg, msg
            return msg["result"]
        assert msg["method"] == "textDocument/publishDiagnostics", msg
        info = msg["params"]
        diagnostics[info["uri"]] = info["diagnostics"]


def position(line, character):
    return dict(line=line, character=character)


def opened(uri, text):
    send("textDocument/didOpen", dict(textDocument=dict(
        uri=uri, text=text, version=1, languageId="stag")))


def change(uri, version, text, **edit):
    send("textDocument/didChange", dict(textDocument=dict(uri=uri, version=version),
                                        contentChanges=[dict(text=text, **edit)]))


def query(uri, method, line=0, col=4, **params):
    return request("textDocument/" + method, textDocument=dict(uri=uri),
                   position=position(line, col), **params)


def labels(uri, line, col):
    return {x["label"] for x in query(uri, "completion", line, col)}


def close(uri):
    send("textDocument/didClose", dict(textDocument=dict(uri=uri)))


def language():
    uri = "untitled:language.stag"
    opened(uri, "let f f = f\rlet g x x = x\rlet y = 1")
    for line, col, expected in [(0, 10, 6), (1, 12, 8)]:
        where = query(uri, "definition", line, col)
        assert where and where["range"]["start"] == position(line, expected), (where, diagnostics)
        refs = query(uri, "references", line, col, context=dict(includeDeclaration=True))
        assert len(refs) == 2, refs
    assert "x" in labels(uri, 1, 13)
    change(uri, 2, "type t = A of int\nlet f arg = match arg with A (x) -> x")
    assert query(uri, "definition", 1, 27)["range"]["start"] == position(0, 9)
    assert query(uri, "definition", 1, 36)["range"]["start"] == position(1, 30)
    text = "type inner = {value : int}\ntype outer = {child : inner}\nlet f (a : outer) = a"
    change(uri, 3, text)
    assert "a" in labels(uri, 2, len(text.splitlines()[-1]))
    for version, suffix, member in [(4, ".", "child"), (5, ".child.", "value")]:
        change(uri, version, text + suffix)
        items = labels(uri, 2, len(text.splitlines()[-1] + suffix))
        assert member in items, (items, diagnostics)
    change(uri, 6, text + ".child.value\nlet r = {value = 42}")
    assert "int" in query(uri, "hover", 3, 9)["contents"]["value"]
    assert query(uri, "definition", 2, 28)["range"]["start"] == position(0, 14)

    alias = 'module S = Core.String\nlet count = S.length "ok"'
    change(uri, 7, alias)
    assert "int" in query(uri, "hover", 1, 20)["contents"]["value"]
    change(uri, 8, alias.split("length")[0])
    assert "length" in labels(uri, 1, 14)
    code = "module A = struct type t = X let f (x : t) = x end\nmodule B = A\nlet v = B.f B.X"
    change(uri, 9, code)
    assert query(uri, "definition", 0, code.index(": t") + 2)["range"]["start"] == position(0, 23)
    assert query(uri, "definition", 2, 10)["range"]["start"] == position(0, 33)
    assert "location" in query(uri, "documentSymbol")[0]
    change(uri, 10, "(* 😀\rabc *)\rlet n = 1\rlet y = n")
    assert query(uri, "definition", 3, 8)["range"]["start"] == position(2, 4)
    data = query(uri, "semanticTokens/full")["data"]
    assert data[:10] == [0, 0, 5, 10, 0, 1, 0, 6, 10, 0], data
    change(uri, 11, "2", range=dict(start=position(2, 8), end=position(2, 9)))
    send("textDocument/didSave", dict(textDocument=dict(uri=uri), text=None))
    assert "int" in query(uri, "hover", 2, 4)["contents"]["value"]
    change(uri, 12, 'let%expect_test "" = ()\nlet%bench "" = ()')
    assert all(symbol["name"] for symbol in query(uri, "documentSymbol"))
    change(uri, 13, r'let%expect_test "\255" = ()')
    assert "�" in query(uri, "documentSymbol")[0]["name"]
    change(uri, 14, "module M = struct " * 70 + "let x = 1" + " end" * 70)
    assert query(uri, "documentSymbol")
    change(uri, 15, 'let broken : int = "bad"')
    query(uri, "documentSymbol")
    assert diagnostics[uri] and all("relatedInformation" not in d for d in diagnostics[uri])
    change(uri, 16, "module type S = sig type t val id : t -> t end\n"
           "module type T = sig include S end\nlet f {M : T} (x : M.t) = M.id x")
    assert query(uri, "definition", 2, 31)["range"]["start"] == position(2, 15)
    assert "id" in labels(uri, 1, 28)
    change(uri, 17, "let upper = Core.String.uppercase\nlet show = print_endline")
    for line, col in [(0, len("let upper = Core.String.uppercase")), (1, len("let show = print_endline"))]:
        assert "->" in query(uri, "hover", line, col)["contents"]["value"]
    data = query(uri, "semanticTokens/full")["data"]
    assert data[-2] == 2, data
    change(uri, 18, "let x = 1\nlet p = `x")
    assert query(uri, "definition", 1, 9) is None
    change(uri, 19, "module A = struct type t = X let id x = x end\nmodule B = A\nlet v = B.X")
    assert {"X", "t", "id"} <= labels(uri, 2, 10)
    change(uri, 20, "module M : sig val x : int end = struct let x = 1 let hidden = 2 end\nlet y = M.x")
    assert "hidden" not in labels(uri, 1, 10)
    change(uri, 21, "let x = 1\nlet f x = x\nlet bad : int = true")
    result = query(uri, "definition", 1, 10)
    assert result is None or result["range"]["start"] == position(1, 6), result
    change(uri, 22, "include%apply.M.m (struct let example = 1 end)")
    assert query(uri, "documentSymbol")[0]["name"] == "example"
    change(uri, 23, "let broken x =\n  unknown x")
    detail = query(uri, "hover", 0, 5)["contents"]["value"]
    assert "unknown" not in detail
    generic = ("type left = {one : int}\ntype right = {two : int}\n"
               "type wrap['a] = {child : 'a}\nlet g (b : wrap[right]) = b.child.two\n"
               "let f (a : wrap[left]) = a")
    change(uri, 24, generic)
    query(uri, "documentSymbol")
    assert not diagnostics[uri], diagnostics
    detail = query(uri, "completion", 3, generic.splitlines()[3].index(".") + 1)
    assert "right" in next(x["detail"] for x in detail if x["label"] == "child"), detail
    change(uri, 25, generic + ".child.")
    fields = labels(uri, 4, len(generic.splitlines()[-1] + ".child."))
    assert "one" in fields and "two" not in fields, fields
    change(uri, 26, "module A = struct let x = 1 end\ntype t = A\nlet y = A.x")
    target = query(uri, "definition", 2, 8)
    assert target and target["range"]["start"] == position(0, 7), target
    change(uri, 27, "let x = 1\nlet f arg = let x = true in x + 1")
    target = query(uri, "definition", 1, 28)
    assert target is None or target["range"]["start"] == position(1, 16), target
    close(uri)
    anonymous = "untitled:Untitled-1"
    opened(anonymous, "let x : int = true")
    query(anonymous, "documentSymbol")
    assert diagnostics[anonymous]
    close(anonymous)


def audit_language():
    uri = "untitled:audit.stag"
    arm = "let f v = match v with A x | B x -> x"
    opened(uri, "type t = A of int | B of int\n" + arm)
    sites = [i for i, c in enumerate(arm) if c == "x"]
    for col in sites:
        refs = query(uri, "references", 1, col, context=dict(includeDeclaration=True))
        assert sorted(r["range"]["start"]["character"] for r in refs) == sites, (refs, diagnostics)
    assert len(query(uri, "definition", 1, sites[-1])) == 2
    change(uri, 2, "module A = struct let x = 1 end\nmodule B = A\nlet v = B.x")
    assert query(uri, "definition", 2, 8)["range"]["start"] == position(1, 7)
    refs = query(uri, "references", 1, 7, context=dict(includeDeclaration=True))
    assert len(refs) == 2, refs
    change(uri, 3, "module M : sig val x : int end = struct exception Hidden let x = 1 end\nlet y = M.x")
    assert "Hidden" not in labels(uri, 1, 10)
    record = ("type t = {field : int}\ntype alias = t\nlet t = 2\nlet r : alias = {field = 1}\n"
              "module M = struct let v = r.field end")
    change(uri, 4, record)
    entries = query(uri, "completion", 3, 0)
    assert len([e for e in entries if e["label"] == "t"]) == 2, (entries, diagnostics)
    assert "field" in labels(uri, 4, record.splitlines()[4].index(".") + 1)
    bench = 'let%bench "measure" n in [1; 2] = n'
    change(uri, 5, bench)
    assert query(uri, "definition", 0, len(bench)-1)["range"]["start"] == position(0, bench.index(" n ") + 1)
    change(uri, 6, 'let%expect_test "    " = ()')
    assert query(uri, "documentSymbol")[0]["name"] == "<unnamed test>"
    shadow = ("module M = struct let outer = 1 end\nmodule N = struct\n"
              "module M = struct let inner = 1 end\nlet y = M.inner end")
    change(uri, 7, shadow)
    members = labels(uri, 3, 10)
    assert "inner" in members and "outer" not in members, (members, diagnostics)
    change(uri, 8, "let f old = old")
    change(uri, 9, "let f old = old\nlet h x = ")
    assert "old" not in labels(uri, 1, 10)
    local = "let f (_ : unit) = let module M = A in M.x"
    change(uri, 10, "module A = struct let x = 1 end\n" + local + "\n" + local.replace("let f", "let g"))
    for row in (1, 2):
        target = query(uri, "definition", row, local.index("M.x"))
        assert target and target["range"]["start"] == position(row, local.index("M =")), (target, diagnostics)
    change(uri, 11, "let v0 = 1\n" + "\n".join(
        f"let v{i} = (v{i-1}, v{i-1})" for i in range(1, 16)))
    detail = query(uri, "hover", 15, 5)["contents"]["value"]
    assert "…" in detail and len(detail.encode()) < 4200, len(detail)
    modules = ("module A = struct let inside = 1 module Child = struct let deep = 1 end end\n"
               "module M = struct let outside = 2 end\n")
    local = "let f (_ : unit) = let module M = A in M."
    change(uri, 12, modules + local)
    items = labels(uri, 2, len(local))
    assert {"inside", "Child"} <= items and "outside" not in items, (items, diagnostics)
    change(uri, 13, modules + local + "Child.")
    assert "deep" in labels(uri, 2, len(local + "Child."))
    change(uri, 14, modules + local + "inside\nlet x = M.")
    assert labels(uri, 3, 10) == {"outside"}
    variants = " | ".join(f"C{i}" for i in range(128))
    change(uri, 15, f"type t = {variants}\nlet x = C127")
    assert query(uri, "definition", 1, 9)["range"]["start"] == position(0, 9 + variants.index("C127"))
    values = "module A = struct type t = { field : int } let r = { field = 1 } end\n"
    change(uri, 16, values + local + "r.")
    assert "field" in labels(uri, 1, len(local + "r.")), diagnostics
    close(uri)


def private_fields(root):
    project = root / "private"
    project.mkdir()
    (project / "stag-project").touch()
    (project / "stag").write_text("(library (name sealed))")
    item = project / "item.stag"
    (project / "item.stagi").write_text("type t\nval make : t")
    body = "type t = { secret : int }\nlet make = { secret = 1 }\nlet get (r : t) = r."
    item.write_text(body + "secret")
    opened(item.as_uri(), item.read_text())
    consumer = (project / "consumer.stag").as_uri()
    control = "type public = { shown : int }\nlet check (p : public) = p.shown\n"
    client = control + "let f (r : Item.t) = r"
    opened(consumer, client)
    query(consumer, "documentSymbol")
    assert not diagnostics[consumer] and not diagnostics[item.as_uri()], diagnostics
    assert "secret" in labels(item.as_uri(), 2, len(body.splitlines()[2])), diagnostics
    assert "shown" in labels(consumer, 1, control.splitlines()[1].index(".") + 1)
    change(consumer, 2, client + ".")
    assert "secret" not in labels(consumer, 2, len(client.splitlines()[2]) + 1)
    close(consumer)
    change(item.as_uri(), 2, body)
    assert "secret" in labels(item.as_uri(), 2, len(body.splitlines()[2])), diagnostics
    inner = "module M = struct type u = { hidden : int } end\nlet read (r : M.u) = r."
    change(item.as_uri(), 3, item.read_text() + "\n" + inner)
    assert "hidden" in labels(item.as_uri(), 4, len(inner.splitlines()[1])), diagnostics
    sealed = inner.replace("module M =", "module M : sig type u end =")
    source = item.read_text() + "\n" + control + sealed
    change(item.as_uri(), 4, source[:-1])
    query(item.as_uri(), "documentSymbol")
    assert not diagnostics[item.as_uri()], diagnostics
    assert "shown" in labels(item.as_uri(), 4, control.splitlines()[1].index(".") + 1)
    change(item.as_uri(), 5, source)
    assert "hidden" not in labels(item.as_uri(), 6, len(inner.splitlines()[1]))
    close(item.as_uri())
    shutil.rmtree(project)


def retarget(root):
    def project(name):
        directory = root / name
        directory.mkdir()
        (directory / "stag-project").touch()
        (directory / "stag").write_text("(library (name example))")
        dep = directory / "dep.stag"
        dep.write_text("let value = 1")
        user = (directory / "user.stag").as_uri()
        opened(user, "let x = Dep.value")
        return dep, user

    first, a = project("first")
    second, b = project("second")
    link = root / "link.stag"
    link.symlink_to(first)
    uri = link.as_uri()
    opened(second.as_uri(), "let value = true")
    opened(uri, 'let value = "overlay"')

    def check(user, target, ty):
        assert query(user, "definition", col=13)["uri"] == target, diagnostics
        assert ty in query(user, "hover", col=13)["contents"]["value"]

    check(a, uri, "string")
    check(b, second.as_uri(), "bool")
    link.unlink()
    link.symlink_to(second)
    send("workspace/didChangeWatchedFiles", dict(changes=[dict(uri=uri, type=2)]))
    check(a, first.as_uri(), "int")
    check(b, uri, "string")
    change(second.as_uri(), 2, "let value = false")
    check(b, second.as_uri(), "bool")
    link.unlink()
    link.symlink_to(first)
    send("textDocument/didSave", dict(textDocument=dict(uri=uri)))
    check(a, uri, "string")
    check(b, second.as_uri(), "bool")
    for opened_uri in (uri, second.as_uri(), a, b):
        close(opened_uri)
    link.unlink()
    for dep in (first, second):
        shutil.rmtree(dep.parent)


def membership(root):
    directory = root / "new"
    directory.mkdir()
    standalone = (root / "standalone.stag").as_uri()
    text = "type t = {value : int}\nlet f (r : t) = r"
    opened(standalone, text)
    change(standalone, 2, text + ".")
    marker = directory / "stag-project"
    (directory / "stag").write_text("(library (name newlib))")
    main = directory / "main.stag"
    main.write_text("let result = Dep.answer")
    dep = directory / "dep.stag"
    dep.write_text("let answer = 42")
    uri = main.as_uri()
    opened(uri, main.read_text())
    query(uri, "documentSymbol")
    assert diagnostics[uri]
    moving = (directory / "moving.stag").as_uri()
    opened(moving, text)
    change(moving, 2, text + ".")
    opened(marker.as_uri(), "")
    assert "value" in labels(moving, 1, len(text.splitlines()[1]) + 1)
    close(moving)
    assert query(uri, "definition", col=18)["uri"] == dep.as_uri()
    assert "value" in labels(standalone, 1, len(text.splitlines()[1]) + 1)
    close(standalone)
    marker.touch()
    send("textDocument/didSave", dict(textDocument=dict(uri=marker.as_uri())))
    close(marker.as_uri())
    assert query(uri, "definition", col=18)["uri"] == dep.as_uri()
    dep.write_text("let changed = 42")
    query(uri, "documentSymbol")
    assert diagnostics[uri]
    dep.write_text("let answer = 42")
    send("workspace/didChangeWatchedFiles", dict(changes=[dict(uri=dep.as_uri(), type=2)]))
    assert query(uri, "definition", col=18)["uri"] == dep.as_uri()
    assert not diagnostics[uri]
    dep.write_text("let changed = 42")
    other = (directory / "another.stag").as_uri()
    opened(other, "let x = 1")
    query(uri, "documentSymbol")
    assert diagnostics[uri]
    close(other)
    dep.write_text("let answer = 42")
    marker.unlink()
    send("workspace/didChangeWatchedFiles", dict(changes=[dict(uri=marker.as_uri(), type=3)]))
    query(uri, "documentSymbol")
    assert diagnostics[uri]
    marker.touch()
    assert query(uri, "definition", col=18)["uri"] == dep.as_uri()
    virtual = directory / "virtual"
    config = (virtual / "stag").as_uri()
    opened(config, "(library (name virt))")
    orphans = [(virtual / f"orphan{i}.stagi").as_uri() for i in range(4)]
    for orphan in orphans:
        opened(orphan, "val hidden : int")
    child = (virtual / "child.stag").as_uri()
    opened(child, "let answer = 7")
    consumer = (virtual / "main.stag").as_uri()
    opened(consumer, "let value = Child.answer")
    target = query(consumer, "definition", col=20)
    assert target and target["uri"] == child, (target, diagnostics)
    change(child, 2, "let f x = x\nlet answer = f 1")
    change(consumer, 2, "let value : string = Child.answer")
    target = query(child, "definition", 0, 10)
    assert target and target["range"]["start"] == position(0, 6), (target, diagnostics)
    close(consumer)
    close(child)
    for orphan in orphans:
        close(orphan)
    close(config)
    close(uri)
    shutil.rmtree(directory)


def overlays(root):
    project = root / "macros-project"
    project.mkdir()
    (project / "stag-project").touch()
    shutil.copytree("frontend/macros", project / "macros")
    app = project / "app"
    app.mkdir()
    stanza = "(executable (name example) (libraries macros))"
    (app / "stag").write_text(stanza)
    main = app / "main.stag"
    main.write_text("let test v = let%apply.Macros.Bind.ok x = v in Ok x\nlet z = Fresh.value")
    link = root / "alias"
    link.symlink_to(project, target_is_directory=True)
    fresh = (link / "app/fresh.stag").as_uri().replace("file:///", "file://localhost/") + "?q#part"
    opened(fresh, "let value = 7")
    uri = main.as_uri()
    opened(uri, main.read_text())
    assert query(uri, "definition", 1, 14)["uri"] == fresh, diagnostics
    assert not diagnostics[uri], diagnostics
    for name in ["README.md", "invalid-name.stag", "orphan.stagi", "stag"]:
        other = (app / name).as_uri()
        opened(other, stanza if name == "stag" else "")
        assert query(uri, "definition", 1, 14)["uri"] == fresh, diagnostics
        assert not diagnostics[uri], diagnostics
        if name == "stag":
            change(other, 2, "(executable (name example))")
            query(uri, "documentSymbol")
            assert diagnostics[uri], diagnostics
        close(other)
    config = (project / "stag-project").as_uri()
    opened(config, "(ignored_dirs macros)")
    query(uri, "documentSymbol")
    assert diagnostics[uri], diagnostics
    close(config)
    query(uri, "documentSymbol")
    assert not diagnostics[uri], diagnostics
    canonical = (app / "fresh.stag").as_uri()
    opened(canonical, "let changed = 7")
    query(uri, "documentSymbol")
    assert diagnostics[uri]
    change(canonical, 2, "let value = 9")
    assert query(uri, "definition", 1, 14)["uri"] == canonical
    close(uri)
    close(canonical)
    close(fresh)


def test(root):
    assert request("initialize", capabilities={})["capabilities"]["hoverProvider"]
    send("initialized", {})
    send("$/cancelRequest", {"id": 1})
    uri = "untitled:rag.stag"
    opened(uri, "let expression = 42\n")
    hover = query(uri, "hover")["contents"]["value"]
    assert hover.startswith("```stag\n") and "int" in hover, hover
    assert not diagnostics[uri], diagnostics
    change(uri, 2, 'let expression : int = "oops"\n')
    query(uri, "documentSymbol")
    assert any(d["severity"] == 1 and d["code"] for d in diagnostics[uri]), diagnostics
    change(uri, 3, "42", range=dict(start=position(0, 23), end=position(0, 29)))
    assert "int" in query(uri, "hover")["contents"]["value"], diagnostics
    assert not diagnostics[uri], diagnostics
    change(uri, 4, "(* 😀é *) let expression = 1\r\nlet copy = expression")
    assert query(uri, "hover", col=14)["range"]["start"] == position(0, 14)
    assert query(uri, "definition", 1, 12)["range"]["start"] == position(0, 14)
    assert query(uri, "semanticTokens/full")["data"][3] == 10
    large = "(* " + "😀" * 6000 + " *)\nlet expression = 1"
    send("textDocument/didSave", dict(textDocument=dict(uri=uri), text=large))
    assert query(uri, "hover", 1)["range"]["start"] == position(1, 4)
    send("textDocument/didClose", dict(textDocument=dict(uri=uri)))

    language()
    audit_language()
    private_fields(root)
    retarget(root)
    membership(root)
    overlays(root)
    shutil.rmtree(root / "macros-project")
    (root / "alias").unlink()
    (root / "stag-project").touch()
    lib = root / "my lib"
    lib.mkdir()
    (lib / "stag").write_text("(library (name tools))\n")
    helper = lib / "helper.stag"
    helper.write_text("let answer = 42\nlet f answer = answer\n")
    interface = lib / "helper.stagi"
    interface.write_text("val answer : int\n")
    app = root / "app"
    app.mkdir()
    (app / "stag").write_text("(executable (name demo) (libraries tools))\n")
    main = app / "main.stag"
    main.write_text("let result = Tools.Helper.answer\n")
    uri = main.as_uri()
    opened(uri, main.read_text())
    target = query(uri, "definition", col=27)
    assert target and target["uri"] in {helper.as_uri(), interface.as_uri()}, (target, diagnostics)
    assert target["range"]["start"] == position(0, 4)
    refs = query(uri, "references", col=27, context=dict(includeDeclaration=True))
    assert len(refs) == 3, refs
    assert {r["uri"] for r in refs} >= {uri, helper.as_uri(), interface.as_uri()}, refs
    assert not diagnostics[uri], diagnostics
    interface.write_text("val answer : string\n")
    query(uri, "documentSymbol")
    assert diagnostics[uri], diagnostics
    interface.unlink()
    send("workspace/didChangeWatchedFiles", dict(changes=[dict(uri=interface.as_uri(), type=3)]))
    query(uri, "documentSymbol")
    assert not diagnostics[uri], diagnostics
    interface.write_text("val answer : int\n")
    change(uri, 2, "let result = Tools.Helper.")
    members = query(uri, "completion", col=26)
    assert "answer" in [c["label"] for c in members], members
    change(uri, 3, "let result = .Tools.Helper.answer")
    assert query(uri, "definition", col=28)["uri"] in {helper.as_uri(), interface.as_uri()}
    rooted = (app / "rooted.stag").as_uri()
    opened(rooted, "module Tools = struct module Helper = struct let local = 0 end end\nlet x = .Tools.Helper.answer")
    items = {x["label"] for x in query(rooted, "completion", 1, 22)}
    assert "answer" in items and "local" not in items, items
    body = "let f arg = (arg, .Tools.Helper.answer)"
    change(rooted, 2, "type record = {own_field : int}\n" + body)
    ordinary = {x["label"] for x in query(rooted, "completion", 1, body.index(","))}
    assert {"arg", "own_field", "let"} <= ordinary, (ordinary, diagnostics)
    roots = {x["label"] for x in query(rooted, "completion", 1, body.index(".") + 1)}
    assert "Tools" in roots and roots.isdisjoint({"arg", "own_field", "let"}), roots
    close(rooted)
    change(uri, 4, main.read_text())
    alias = (app / "alias.stag").as_uri()
    opened(alias, "module H = Tools.Helper\nlet y = H.answer")
    change(alias, 2, "module H = Tools.Helper\nlet y = H.")
    assert "answer" in {x["label"] for x in query(alias, "completion", 1, 10)}
    interface.write_text("")
    assert "answer" not in {x["label"] for x in query(alias, "completion", 1, 10)}
    interface.write_text("val answer : int\n")
    close(alias)
    opened(helper.as_uri(), "let answer = 0\nlet hidden = 1\n")
    assert query(uri, "definition", col=27)
    labels = {c["label"] for c in query(uri, "completion", col=26)}
    assert "answer" in labels and "hidden" not in labels, labels
    change(helper.as_uri(), 2, "\nlet answer = 7\n")
    assert query(uri, "definition", col=27)["range"]["start"] == position(1, 4)
    send("textDocument/didClose", dict(textDocument=dict(uri=helper.as_uri())))
    assert query(uri, "definition", col=27)["range"]["start"] == position(0, 4)
    assert not diagnostics[helper.as_uri()]
    send("textDocument/didClose", dict(textDocument=dict(uri=uri)))
    opened(helper.as_uri(), helper.read_text())
    refs = query(helper.as_uri(), "references", context=dict(includeDeclaration=False))
    assert [r["uri"] for r in refs] == [uri], refs

    # Library-wide signatures hide implementation pages from consumers.
    (lib / "tools.stagi").write_text("module Helper : sig val answer : int end\n")
    client = root / "client"
    (client / "node").mkdir(parents=True)
    (client / "stag").write_text(
        "(library (name client) (libraries tools) "
        "(select platform ((js node) (implementation node/platform.stag))))")
    (client / "platform.stagi").write_text("val result : int\n")
    selected = client / "node/platform.stag"
    selected.write_text(main.read_text())
    send("textDocument/didSave", dict(textDocument=dict(uri=helper.as_uri())))
    refs = query(helper.as_uri(), "references", context=dict(includeDeclaration=False))
    assert sorted(r["uri"] for r in refs) == sorted([uri, selected.as_uri()]), refs
    assert any(d["code"] == "library-interface" and d["severity"] == 2
               for d in diagnostics[helper.as_uri()]), diagnostics
    (client / "posix").mkdir()
    (client / "stag").write_text(
        "(library (name client) (libraries tools) "
        "(select platform ((js node) (implementation node/platform.stag)) "
        "((native posix) (implementation posix/platform.stag))))")
    native = client / "posix/platform.stag"
    shared = client / "shared.stag"
    native.write_text(main.read_text())
    shared.write_text(main.read_text())
    opened(shared.as_uri(), shared.read_text())
    refs = query(shared.as_uri(), "references", col=27, context=dict(includeDeclaration=False))
    expected = [uri, shared.as_uri(), selected.as_uri(), native.as_uri()]
    assert sorted(r["uri"] for r in refs) == sorted(expected), refs
    send("textDocument/didClose", dict(textDocument=dict(uri=helper.as_uri())))
    close(shared.as_uri())
    native.unlink()
    opened(shared.as_uri(), shared.read_text())
    query(shared.as_uri(), "documentSymbol")
    assert any("[native posix]" in d["message"] for d in diagnostics[shared.as_uri()]), diagnostics
    close(shared.as_uri())
    native.write_text(main.read_text())
    # The dependency fails before the library signature can be checked.
    broken = root / "broken"
    broken.mkdir()
    (broken / "stag").write_text("(library (name broken))")
    (broken / "bad.stag").write_text("let x : int = true")
    (lib / "stag").write_text("(library (name tools) (libraries broken))")
    signature = lib / "tools.stagi"
    opened(signature.as_uri(), "module Helper : sig val answer : Broken.Bad.t end")
    assert query(signature.as_uri(), "documentSymbol")
    errors = diagnostics[signature.as_uri()]
    assert len(errors) == 1 and errors[0]["code"] == "project-check", errors
    close(signature.as_uri())
    # Native selection has a cycle. Later unsupported platforms must not mask it.
    (client / "stag").write_text(
        "(library (name client) (libraries client) "
        "(select platform ((native posix) (implementation posix/platform.stag))))")
    opened(shared.as_uri(), "let x = 1")
    query(shared.as_uri(), "documentSymbol")
    errors = diagnostics[shared.as_uri()]
    assert any("Dependency cycle" in d["message"] for d in errors), errors
    close(shared.as_uri())
    opened("untitled:a", "let x = 1")
    opened("untitled:b", "let x = 2")
    refs = query("untitled:a", "references", context=dict(includeDeclaration=True))
    assert [r["uri"] for r in refs] == ["untitled:a"], refs

    # Cross-dependency LSP: (path ...) dep go-to-definition, hover, live edits,
    # and offline diagnostic when a git dep is not yet fetched.
    dep_workspace = root / "dep_ws"
    dep_pkg = dep_workspace / "ext_lib"
    dep_consumer = dep_workspace / "consumer"
    dep_pkg.mkdir(parents=True)
    dep_consumer.mkdir(parents=True)
    (dep_pkg / "stag").write_text("(library (name ext_lib))\n")
    dep_val = dep_pkg / "val.stag"
    dep_val.write_text("let answer = 42\n")
    (dep_consumer / "stag-project").write_text('(dep ext_lib (path "../ext_lib"))\n')
    (dep_consumer / "stag").write_text("(executable (name app) (libraries ext_lib))\n")
    dep_main = dep_consumer / "main.stag"
    dep_main_text = "let total : int = Ext_lib.Val.answer\n"
    dep_main.write_text(dep_main_text)
    opened(dep_main.as_uri(), dep_main_text)
    # Hover and go-to-definition across dependency root
    hover = query(dep_main.as_uri(), "hover", line=0, col=32)
    assert hover and "int" in hover["contents"]["value"], (hover, diagnostics)
    defn = query(dep_main.as_uri(), "definition", line=0, col=32)
    assert defn and defn["uri"] == dep_val.as_uri(), (defn, diagnostics)
    assert diagnostics.get(dep_main.as_uri()) == [], diagnostics
    # Live unsaved edit in (path ...) dependency immediately updates consumer diagnostics!
    opened(dep_val.as_uri(), "let answer = true\n")
    query(dep_main.as_uri(), "documentSymbol")
    assert diagnostics.get(dep_main.as_uri()), (
        "Expected type error in consumer after live edit in path dep", diagnostics)
    # Fixing the path dep clears consumer diagnostics again
    change(dep_val.as_uri(), 2, "let answer = 99\n")
    hover2 = query(dep_main.as_uri(), "hover", line=0, col=32)
    assert hover2 and "int" in hover2["contents"]["value"], (hover2, diagnostics)
    assert diagnostics.get(dep_main.as_uri()) == [], diagnostics
    # References from dependency file include consumer file
    dep_refs = query(dep_val.as_uri(), "references", line=0, col=5,
                     context=dict(includeDeclaration=True))
    assert {r["uri"] for r in dep_refs} == {dep_val.as_uri(), dep_main.as_uri()}, dep_refs
    # Breaking an external (path ...) dep's manifest and then repairing it via overlay
    # preserves dependency tracking and clears consumer diagnostics!
    dep_stag = dep_pkg / "stag"
    opened(dep_stag.as_uri(), "(library (name")
    query(dep_main.as_uri(), "documentSymbol")
    assert diagnostics.get(dep_main.as_uri()), (
        "Expected consumer error when dep stag manifest is broken", diagnostics)
    change(dep_stag.as_uri(), 2, "(library (name ext_lib))\n")
    hover3 = query(dep_main.as_uri(), "hover", line=0, col=32)
    assert hover3 and "int" in hover3["contents"]["value"], (hover3, diagnostics)
    assert diagnostics.get(dep_main.as_uri()) == [], diagnostics
    close(dep_stag.as_uri())
    close(dep_val.as_uri())
    close(dep_main.as_uri())

    # Unfetched git dep in LSP surfaces a clear offline diagnostic without blocking
    unfetched = dep_workspace / "unfetched"
    unfetched.mkdir()
    (unfetched / "stag-project").write_text(
        '(dep ghost (git "file:///nonexistent/ghost.git" (ref "main")))\n')
    (unfetched / "stag").write_text("(executable (name ghost_app))\n")
    ghost_main = unfetched / "main.stag"
    ghost_main.write_text("let x = 1\n")
    opened(ghost_main.as_uri(), "let x = 1\n")
    query(ghost_main.as_uri(), "documentSymbol")
    ghost_diags = diagnostics.get(ghost_main.as_uri(), [])
    assert any("offline" in d["message"].lower() for d in ghost_diags), ghost_diags
    close(ghost_main.as_uri())

    assert request("shutdown") is None
    send("exit", {})
    assert process.wait(timeout=10) == 0


try:
    with tempfile.TemporaryDirectory(dir="_build") as directory:
        test(Path(directory).resolve())
    outgoing.close()
    assert subprocess.run(command, input=b"", timeout=20).returncode == 1

    def frame(method, params, **fields):
        payload = json.dumps(dict(jsonrpc="2.0", method=method, params=params, **fields)).encode()
        return b"Content-Length: %d\r\n\r\n" % len(payload) + payload

    formats = dict(contentFormat=["plaintext", "markdown"])
    doc = dict(uri="untitled:plain")
    batch = (frame("initialize", dict(capabilities=dict(textDocument=dict(hover=formats))), id=1)
             + frame("textDocument/didOpen", dict(textDocument=dict(**doc, version=1, text="let x = 1")))
             + frame("textDocument/hover", dict(textDocument=doc, position=position(0, 4)), id=2)
             + frame("shutdown", {}, id=3))
    reply = subprocess.run(command, input=batch, capture_output=True, timeout=30, check=True)
    assert b'"kind":"plaintext"' in reply.stdout, reply.stdout
    body = b'{"jsonrpc":"2.0","method":"exit"}'
    premature = b"Content-Length: %d\r\n\r\n" % len(body) + body
    assert subprocess.run(command, input=premature, timeout=20).returncode == 1
    assert b"--stdio" in subprocess.check_output(command + ["--help"], timeout=20)
    print("LSP stdio passed")
finally:
    if process.poll() is None:
        process.kill()
        process.wait()
