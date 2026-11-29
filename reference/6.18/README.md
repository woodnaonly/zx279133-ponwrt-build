# The 6.18 generation, kept as a reference

`zx279133-np.c` here is the 6.18 generation's copy of the switch engine's
NP driver: the one this board has been running since the 6.18 line, with
the vendor's table set and the vendor's own allocator.

**It is not compiled and it is not copied into any tree.**  The 6.18 line
is retired: it is no longer maintained, no longer built and no longer
published.  What is left of it is here, because one gate still needs it.

`tools/check-sk-9132-sdt-set.py` compares the 7.3 tree's `np.c` against
this file, item for item and in the vendor's order, and then checks the
allocation against the bases the board itself measured (docs/31).  The
point of the comparison is that it is between two generations: a gate that
carried its own copy of the vendor's table set would prove only that the
copy did not change.  This file is that other generation.

So the rules for this file are:

  * it does not change when the 7.3 line changes, and it does not change
    when the tree's own `np.c` changes - if it did, the comparison would
    compare the two generations with each other, and the vendor's table
    set would no longer be checked against anything;
  * it is not a source of build input, and nothing may copy it into a
    kernel tree;
  * the 7.3 line's `paths:` collects `reference/**`, so a change here does
    start a build - a change to the reference changes what the gate
    accepts.
