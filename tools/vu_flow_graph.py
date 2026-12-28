"""Loops and cuts in the flow graph of a VU1 routine.

A graph is given by the nodes it is entered at and a function from a node to
the list of nodes it continues at.
"""


def components(roots, successors):
    """Each reachable node's strongly connected component, as a frozenset."""
    # Tarjan's algorithm without recursion: a routine can chain over a
    # thousand blocks, deeper than Python's recursion limit.
    index, low, stack, on_stack, component = {}, {}, [], set(), {}
    path = []

    def enter(node):
        index[node] = low[node] = len(index)
        stack.append(node)
        on_stack.add(node)
        path.append((node, iter(successors(node))))

    for root in roots:
        if root in index:
            continue
        enter(root)
        while path:
            node, targets = path[-1]
            target = next(targets, None)
            if target is not None:
                if target not in index:
                    enter(target)
                elif target in on_stack:
                    low[node] = min(low[node], index[target])
                continue
            path.pop()
            if path:
                parent = path[-1][0]
                low[parent] = min(low[parent], low[node])
            if low[node] == index[node]:
                members = []
                while True:
                    member = stack.pop()
                    on_stack.discard(member)
                    members.append(member)
                    if member == node:
                        break
                for member in members:
                    component[member] = frozenset(members)
    return component


def partition(roots, successors, size_of, max_size):
    """Cut the graph, in depth-first order, into runs of nodes of at most max_size in all.

    A loop that fits in one run stays in one, so that no iteration changes runs.
    """
    order, seen, work = [], set(), list(reversed(roots))
    while work:
        node = work.pop()
        if node in seen:
            continue
        seen.add(node)
        order.append(node)
        work.extend(reversed(successors(node)))
    component = components(roots, successors)
    total = lambda nodes: sum(size_of(node) for node in nodes)
    runs, size, placed = [[]], 0, set()
    for node in order:
        if node in placed:
            continue
        unit = [node]
        if len(component[node]) > 1 and total(component[node]) <= max_size:
            unit = [member for member in order if member in component[node]]
        added = total(unit)
        if runs[-1] and size + added > max_size:
            runs.append([])
            size = 0
        runs[-1].extend(unit)
        placed.update(unit)
        size += added
    return runs
