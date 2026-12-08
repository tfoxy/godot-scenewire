import { ITEM_WALK_LIMIT } from "./extensions";

export interface ParentEdgesView extends Iterable<[number, number | null]> {
  readonly size: number;
  get(id: number): number | null | undefined;
  has(id: number): boolean;
  /** The first-visit key at an index below size. */
  keyAt(index: number): number;
  keys(): IterableIterator<number>;
}

/** Reusable scratch for candidate ancestry. Calling begin() invalidates earlier answers. */
export class ParentEdges implements ParentEdgesView {
  private readonly slots = new Map<number, number>();
  private readonly parents: (number | null)[] = [];
  private readonly generations: number[] = [];
  private readonly order: number[] = [];
  private orderLength = 0;
  private generation = 0;

  begin(): void {
    this.generation++;
    this.orderLength = 0;
    if (this.slots.size <= ITEM_WALK_LIMIT) return;
    this.slots.clear();
    this.parents.length = 0;
    this.generations.length = 0;
    this.order.length = 0;
  }

  set(id: number, parent: number | null): void {
    let slot = this.slots.get(id);
    if (slot === undefined) {
      slot = this.slots.size;
      this.slots.set(id, slot);
    }
    if (this.generations[slot] !== this.generation) {
      this.order[this.orderLength++] = id;
    }
    this.generations[slot] = this.generation;
    this.parents[slot] = parent;
  }

  get(id: number): number | null | undefined {
    const slot = this.slots.get(id);
    return slot !== undefined && this.generations[slot] === this.generation
      ? this.parents[slot]
      : undefined;
  }

  has(id: number): boolean {
    const slot = this.slots.get(id);
    return slot !== undefined && this.generations[slot] === this.generation;
  }

  get size(): number {
    return this.orderLength;
  }

  keyAt(index: number): number {
    return this.order[index];
  }

  *keys(): IterableIterator<number> {
    for (let i = 0; i < this.orderLength; i++) yield this.order[i];
  }

  *[Symbol.iterator](): IterableIterator<[number, number | null]> {
    for (let i = 0; i < this.orderLength; i++) {
      const id = this.order[i];
      yield [id, this.parents[this.slots.get(id)!]];
    }
  }
}
