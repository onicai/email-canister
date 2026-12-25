// The one-time link that makes its first user the admin of a new deployment:
// this page with #claim=<code>. The code is taken out of the address as this
// module loads, before anything else reads it, and is kept in memory only:
// the browser's own reload forgets it, and the link opened again brings it
// back.

import { errorText, type Backend, type Me } from './api'

const PREFIX = '#claim='
const MAX = 200 // characters of a code: the backend takes a few more
// How the backend's refusal of a link begins (k_claim_refused in
// src/store/allowlist.h)
const REFUSED = 'this link does not work'

function take(): string | null {
  const { hash, pathname, search } = window.location
  if (!hash.startsWith(PREFIX)) return null
  window.history.replaceState(null, '', pathname + search)
  return hash.slice(PREFIX.length) || null
}

let code = take()

export const linkInAddress = () => window.location.hash.startsWith(PREFIX)

// Loads the page again, with the link if it was not used yet
export function loadAgain(): void {
  if (code !== null && !linkInAddress())
    window.history.replaceState(null, '', PREFIX + code)
  window.location.reload()
}

export const linkWaits = () => code !== null

export type LinkResult = 'none' | 'admin' | 'refused'

// Uses the link, if the page was opened with one, for who is signed in. Fails
// when that can be tried again, by signing in again.
export async function claimLink(
  api: Backend,
  me: Me
): Promise<{ me: Me; result: LinkResult }> {
  // Another sign-in may use it up while this one waits
  const mine = code
  if (mine === null) return { me, result: 'none' }
  // An admin has no use for it, and would only use it up
  if (me.is_admin) {
    code = null
    return { me, result: 'none' }
  }
  try {
    await api.claim_admin(mine)
  } catch (error) {
    // It may have worked, with the answer lost on the way
    const now = await api.mail_me()
    if (!now.is_admin) {
      if (mine.length <= MAX && !errorText(error).startsWith(REFUSED))
        throw error
      code = null
      return { me: now, result: 'refused' }
    }
  }
  code = null
  return { me: { ...me, is_admin: true }, result: 'admin' }
}
