# The synthetic tree

`make_tree.py` makes the tree pyco base's walk and watcher are measured on: a JavaScript project's shape with its
dependencies installed, 306,785 files from seed 44, the same files for the same seed every time. Measurements use
synthetic trees only, so no real project is ever read. Python's standard library alone; run by hand, never by the build.

Make it in a scratch directory, never in the repository (the tool refuses a root inside it, and one that is not empty),
then initialise it as git, as the measures had it:

```
python3 -I tools/synthetic_tree/make_tree.py <scratch>/tree && git -C <scratch>/tree init -q
```

`--seed N` makes another tree of the same shape. `--list` writes nothing and prints every file the tree would hold, in
the order they are made, so two runs, or two versions of the tool, can be compared with `cmp`.
