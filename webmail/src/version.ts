// Which of two releases is newer, by their numbers

// The parts of X.Y.Z or X.Y.ZrcN, which npm writes X.Y.Z-rcN; a release comes
// after its candidates. Null for anything else, as the dev server's.
function partsOf(version: string): number[] | null {
  const match = /^(\d{1,4})\.(\d{1,4})\.(\d{1,4})(?:-?rc(\d{1,4}))?$/.exec(
    version
  )
  if (!match) return null
  const [, major, minor, patch, candidate] = match
  return [major, minor, patch, candidate ?? Infinity].map(Number)
}

function isOlder(a: number[], b: number[]): boolean {
  const at = a.findIndex((part, i) => part !== b[i])
  return at !== -1 && a[at] < b[at]
}

// The newest release, when one of the versions that run is older: `running`
// has one for each part of the deployment. Null when there is none, or when a
// version is not known or not a release's.
export function newerRelease(
  running: (string | undefined)[],
  latest: string | undefined
): string | null {
  const newest = partsOf(latest ?? '')
  // Only a full release counts
  if (!latest || !newest || newest[3] !== Infinity) return null
  const parts = running.map((version) => partsOf(version ?? ''))
  if (!parts.every((part) => part !== null)) return null
  return parts.some((part) => isOlder(part, newest)) ? latest : null
}
