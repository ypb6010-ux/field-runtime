interface Freshness {
  revision?: number;
  ts: number;
}

export function isNewerPoint(next: Freshness, previous: Freshness | undefined): boolean {
  if (!previous) return true;
  if (next.revision !== undefined && previous.revision !== undefined) {
    return next.revision > previous.revision;
  }
  return next.ts > previous.ts;
}
