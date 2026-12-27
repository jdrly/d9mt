"""What the *_extract.py scripts share: a driver source file, cut by anchors."""
import pathlib
import sys


def fail(msg):
    tag = pathlib.Path(sys.argv[0]).stem.removesuffix("_extract").replace("_", "-")
    print(f"[{tag}] {msg}", file=sys.stderr)
    sys.exit(2)


class Source:
    def __init__(self, path):
        self.path = path.resolve()
        self.lines = path.read_text(encoding="utf-8").split("\n")

    def find(self, anchor):
        hits = [n for n, l in enumerate(self.lines) if l.strip().startswith(anchor)]
        if len(hits) != 1:
            fail(f"{self.path.name}: {anchor!r}: {len(hits)} matches, need exactly 1")
        return hits[0]

    def end(self, start):
        """The line that closes the first brace opened from lines[start] on."""
        depth, opened = 0, False
        for n in range(start, len(self.lines)):
            code = self.lines[n].split("//", 1)[0]
            depth += code.count("{") - code.count("}")
            opened = opened or "{" in code
            if opened and depth == 0:
                return n
        fail(f"{self.path.name}: no closing brace after line {start + 1}")

    def text(self, first, last):
        return f'#line {first + 1} "{self.path}"\n' + "\n".join(self.lines[first:last + 1]) + "\n"

    def block(self, anchor, before=0):
        start = self.find(anchor)
        return self.text(start - before, self.end(start))

    def blocks(self, *anchors):
        return "".join(self.block(a) for a in anchors)
