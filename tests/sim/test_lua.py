"""Lua: scripts, its prompt, what happens when memory runs out, and the tests that Lua's authors
publish with it, which are read from a card."""

import os
import shutil
import tempfile
import unittest

import cards
from board import BOARD, REPO
from simulator import UF2, Simulator

PROMPT = r"(?m)^/\S* # $"
OUTPUT = r"(?m)((?s:.*?))^/\S* # $"
TESTS = os.path.join(REPO, "third_party", "lua", "testes")
# those that fit in the memory there is on a Pico 2 W, and what needs more
SMALL = ["utf8", "events", "bitwise", "bwcoercion", "code", "verybig", "big"]
# left out: main and heavy, which want a shell and memory that are not here, gc and cstack, which run
# out of memory, files, which needs /dev/full, and what only checks a Lua built for tests
LARGE = ["strings", "literals", "tpack", "attrib", "goto", "closure", "pm", "api", "calls", "constructs", "coroutine", "db",
         "errors", "gengc", "locals", "math", "nextvar", "sort", "vararg"]

SCRIPT = r"""
local t = {}
for w in ('the quick brown fox'):gmatch('%a+') do t[#t + 1] = w end
table.sort(t)
print(table.concat(t, ' '), math.maxinteger, 7 // 2, 7 / 2, 2^53)
print(string.format('%.14g %5.2f %q', math.pi, 1e3, 'a\nb'))
local f = assert(io.open('/tmp/lines', 'w'))
f:write('one\n', 2, '\n')
f:close()
for l in io.lines('/tmp/lines') do io.write('[', l, ']') end
print()
local p = io.popen('echo from a shell; exit 3')
print(p:read('l'), p:close())
print(os.getenv('HOME'), os.remove('/tmp/lines'), os.remove('/tmp/lines'))
print(arg[0], ...)
os.exit(4)
"""


class LuaTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.work = tempfile.mkdtemp(prefix="lua-")
        cls.addClassCleanup(shutil.rmtree, cls.work)
        tree, image = os.path.join(cls.work, "tree"), os.path.join(cls.work, "card.img")
        shutil.copytree(TESTS, os.path.join(tree, "lua"), ignore=shutil.ignore_patterns("ltests", "libs"))
        with open(os.path.join(tree, "s.lua"), "w") as f:
            f.write(SCRIPT)
        _, linux = cards.partitioned(image)
        cards.ext2(image, linux, tree)
        cls.sim = Simulator(UF2, card=image, terminal=True, args=("--fast",))
        cls.addClassCleanup(cls.sim.close)
        cls.sim.expect(PROMPT, timeout=20)

    def command(self, line, timeout=30):
        self.sim.send(line + "\r")
        self.sim.expect(r"\n")
        return self.sim.expect(OUTPUT, timeout=timeout).group(1)

    def test_scripts(self):
        self.assertEqual(self.command("lua /mnt/sd/s.lua a 'b c'; echo $?"),
                         "brown fox quick the\t9223372036854775807\t3\t3.5\t9007199254740992.0\n"
                         "3.1415926535898 1000.00 \"a\\\nb\"\n[one][2]\nfrom a shell\tnil\texit\t3\n"
                         "/root\ttrue\tnil\t/tmp/lines: No such file or directory\t2\n/mnt/sd/s.lua\ta\tb c\n4\n")
        self.assertEqual(self.command("printf '#!/bin/lua\\nprint(require(\"m\").x)\\n' > /tmp/r; echo 'return {x = 42}' > /tmp/m.lua; "
                                      "chmod +x /tmp/r; cd /tmp; ./r; cd; rm /tmp/r /tmp/m.lua"), "42\n")
        self.assertIn("syntax error near", self.command("lua -e 'x x'"))

    def test_prompt(self):
        prompt = r"(?m)^> $"
        self.command("rm -f ~/.lua_history")
        self.sim.send("lua\r")
        self.assertIn("Lua 5.5", self.sim.expect(r"(?m)((?s:.*?))^> $").group(1))
        self.sim.send("1 + 41\r")
        self.sim.expect(r"\n42\n> $")
        # a statement on more than one line, which the history has as one
        self.sim.send("for i = 1, 2 do\r")
        self.sim.expect(r"(?m)^>> $")
        self.sim.send("print('n' .. i) end\r")
        self.sim.expect(r"\nn1\nn2\n> $")
        self.sim.send("\x1b[A\x01\x1b[C\x1b[C\x1b[C\x05\r")
        self.sim.expect(r"\nn1\nn2\n> $")
        # Tab completes names in tables, and methods
        self.sim.send("string.form\t('%d', 7)\r")
        self.sim.expect(r"\n7\n> $")
        self.sim.send("io.stdout:wri\t('w', 'x\\n')\r")
        self.sim.expect(r"\nwx\n")
        self.sim.expect(prompt)
        # Ctrl-C gives up the line, a statement begun on lines before it, and what is running
        self.sim.send("no such\x03")
        self.sim.expect(prompt)
        self.sim.send("if true then\r")
        self.sim.expect(r"(?m)^>> $")
        self.sim.send("\x03")
        self.sim.expect(prompt)
        self.sim.send("while true do end\r")
        self.sim.expect(r"\n")
        self.sim.send("\x03")
        self.sim.expect(r"interrupted!(?s:.*)\n> $")
        self.sim.send("\x04")
        self.sim.expect(PROMPT)
        self.assertEqual(self.command("sed -n 1,2p ~/.lua_history; rm ~/.lua_history"), "1 + 41\nfor i = 1, 2 do print('n' .. i) end\n")

    def test_when_memory_runs_out(self):
        # each is an error that the script sees, after which it goes on
        for what, error in (("local t = {} for i = 1, 1e9 do t[i] = {i} end", "not enough memory"),
                            ("local s = 'x' while true do s = s .. s end", "not enough memory"),
                            ("local function f() return 1 + f() end f()", "stack overflow|not enough memory"),
                            ("local function f() return (('x'):gsub('x', f)) end f()", "C stack overflow|not enough memory"),
                            ("local s = ('('):rep(1000) assert(load('return ' .. s))", "C stack overflow|too many C levels|overflow"),
                            ("local t = setmetatable({}, {}) getmetatable(t).__index = function(t, k) return t[k + 1] end print(t[1])",
                             "C stack overflow")):
            with self.subTest(what=what):
                said = self.command(f'lua -e "print(pcall(function() {what} end)) collectgarbage() print(#(\'y\'):rep(9000))"', timeout=60)
                self.assertRegex(said, rf"^false\t.*({error})(?s:.*)\n9000\n$")

    def test_what_lua_is_published_with(self):
        self.command("cd /mnt/sd/lua")
        self.addCleanup(self.command, "cd")
        for name in SMALL + (LARGE if BOARD.memory > 1024 else []):
            with self.subTest(name=name):
                # picolibc takes any name of a locale, and goes on as it was
                said = self.command("lua -e '_U=true _port=true _soft=true os.setlocale=function() end' "
                                    f"{name}.lua > /tmp/said 2>&1; echo $?; tail -n 6 /tmp/said; echo", timeout=100)
                self.assertRegex(said, r"^0\n")


if __name__ == "__main__":
    unittest.main()
