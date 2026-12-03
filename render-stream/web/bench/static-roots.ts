/** Production override driver: absent options allocate no packed table. */
export function readStaticRoots(params: URLSearchParams): Uint32Array | null {
  const value = params.get("static-root");
  if (value === null) return null;
  const ids = value.split(",").map((id) => {
    if (!/^\d+$/.test(id.trim()) || Number(id) > 0xffff_ffff)
      throw new Error("static-root needs comma-separated u32 item ids");
    return Number(id);
  });
  if (new Set(ids).size !== ids.length)
    throw new Error("static-root lists an item twice");
  return new Uint32Array(ids);
}
