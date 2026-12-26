// The item_meta table of a late viewer's first full against the table a frame-0 viewer holds.
//
// The host paces each viewer by its own credits: a frame whose credit has not come back is not sent
// to that viewer, and its next transaction covers it. So the frame-0 viewer may have no transaction
// at the frame at which the other one joined. A row of the first full must then equal the row the
// frame-0 viewer held just before that frame or just after it; with a transaction at the frame
// itself, exactly that one.

/** `frame` is the joiner's first; `frames` the frame-0 viewer's table after each transaction. */
export function firstFullProblems<R>(
  joiner: string,
  frame: number,
  mine: ReadonlyMap<number, R>,
  frames: ReadonlyMap<number, ReadonlyMap<number, R>>,
): string[] {
  const at = frames.get(frame);
  const order = [...frames.keys()].sort((x, y) => x - y);
  const before = order.filter((f) => f < frame).at(-1);
  const after = order.find((f) => f > frame);
  const from =
    at !== undefined
      ? [frame]
      : before !== undefined && after !== undefined
        ? [before, after]
        : [];
  if (from.length === 0)
    return [`A has no transaction at frame ${frame}, nor on both sides of it`];
  const tables = from.map((f) => frames.get(f) as ReadonlyMap<number, R>);
  const where =
    at !== undefined
      ? `frame ${frame}`
      : `frame ${frame} (A's ${before} and ${after})`;
  const problems: string[] = [];
  const ids = new Set([
    ...mine.keys(),
    ...tables.flatMap((t) => [...t.keys()]),
  ]);
  for (const id of ids) {
    const row = mine.get(id);
    // An absent row stays apart from a row whose item has no node (null).
    const text = JSON.stringify(row);
    if (
      tables.some(
        (t) => t.has(id) === mine.has(id) && JSON.stringify(t.get(id)) === text,
      )
    )
      continue;
    if (!mine.has(id))
      problems.push(`${where}: A holds row ${id}, ${joiner}'s full lacks it`);
    else if (tables.every((t) => !t.has(id)))
      problems.push(`${where}: ${joiner}'s full has row ${id}, A does not`);
    else problems.push(`${where}: row ${id} differs`);
  }
  return problems;
}
