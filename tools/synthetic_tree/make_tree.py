# make_tree.py - the synthetic tree pyco base's walk and watcher are measured on. Measurements use synthetic trees
# only: no real project is read.
#
#   python3 -I tools/synthetic_tree/make_tree.py <root> [--seed N] [--list]
#
# The same files for the same seed, every time (seed 44 is the one measured: 306,785 files), shaped like a JavaScript
# project with its dependencies installed. Empty files but for the rule files: what is measured is the walk, not the bytes.
#   src/           ~6,000 files in nested feature directories, the project's own, a debug.log in some
#   dist/          4,000 build outputs (ignored by the root .gitignore)
#   node_modules/  ~290,000 files: 2,400 packages, some scoped, each with lib/, test/ and a few levels below, a few with
#                  a .gitignore or .npmignore of their own and nested node_modules of their own
#   .gitignore     node_modules/, dist/, *.log, coverage/
# `<root>` must not exist or be empty, and must not lie inside the repository this tool is in. `--list` writes nothing
# and prints every file the tree would hold, a path a line, in the order they are made.
import argparse
import os
import random
import sys

parser = argparse.ArgumentParser(description="pyco base's synthetic tree: the same files for the same seed")
parser.add_argument("root")
parser.add_argument("--seed", type=int, default=44)
parser.add_argument("--list", action="store_true", help="print the files the tree would hold, write nothing")
arguments = parser.parse_args()

root = os.path.abspath(arguments.root)
repository = os.path.realpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", ".."))
if not arguments.list:
    existing = os.path.realpath(root)
    if existing == repository or existing.startswith(repository + os.sep):
        sys.exit(f"make_tree.py: {root} is inside the repository {repository}: make the tree in a scratch directory")
    if os.path.exists(root) and (not os.path.isdir(root) or os.listdir(root)):
        sys.exit(f"make_tree.py: {root} exists and is not an empty directory")

generator = random.Random(arguments.seed)
count = 0


def touch(path):
    write(path, "")


def write(path, text):
    global count
    count += 1
    if arguments.list:
        print(os.path.relpath(path, root))
        return
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w") as file:
        file.write(text)


EXTENSIONS = [".js", ".ts", ".json", ".md", ".map", ".d.ts", ".cjs", ".mjs"]
write(os.path.join(root, ".gitignore"), "node_modules/\ndist/\n*.log\ncoverage/\n")

# The project's own sources.
for feature in range(60):
    for depth in range(generator.randint(1, 4)):
        directory = os.path.join(root, "src", f"feature{feature:02d}", *[f"part{level}" for level in range(depth)])
        for index in range(generator.randint(15, 40)):
            touch(os.path.join(directory, f"file{index:03d}{generator.choice(EXTENSIONS)}"))
    if feature % 7 == 0:
        touch(os.path.join(root, "src", f"feature{feature:02d}", "debug.log"))

# Build outputs.
for index in range(4000):
    touch(os.path.join(root, "dist", f"chunk{index // 200:02d}", f"out{index:04d}.js"))


# One installed package: its files over a few directories, sometimes rule files of its own, and - two levels deep at
# most - packages of its own.
def package(directory, depth):
    files = generator.randint(20, 160)
    for index in range(files):
        below = generator.choice(["lib", "lib", "lib/internal", "test", "dist", "types", ""])
        touch(os.path.join(directory, below, f"m{index:03d}{generator.choice(EXTENSIONS)}"))
    touch(os.path.join(directory, "package.json"))
    if generator.random() < 0.08:
        write(os.path.join(directory, ".gitignore"), "*.map\ntest/\n")
    if generator.random() < 0.05:
        write(os.path.join(directory, ".npmignore"), "test/\n*.md\n")
    if depth < 2 and generator.random() < 0.12:
        for nested in range(generator.randint(1, 4)):
            package(os.path.join(directory, "node_modules", f"dep{nested}"), depth + 1)


for index in range(2400):
    name = f"@scope{index % 40}/pkg{index:04d}" if index % 5 == 0 else f"pkg{index:04d}"
    package(os.path.join(root, "node_modules", name), 0)

if arguments.list:
    print(f"{count} files", file=sys.stderr)  # beside the list, not in it
else:
    print(f"{count} files under {root}")
