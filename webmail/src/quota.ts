// How full a mailbox is, and how it gets room: what Full.tsx warns with

import type { MailboxInfo } from './api'

type Space = Pick<MailboxInfo, 'used_bytes' | 'quota_bytes'>

// The most an admin can give a mailbox (k_max_quota_bytes)
const MOST_BYTES = 4n * 1024n ** 3n

// Rounded down, so that 100 is only a mailbox with no room at all
export const percentFull = ({ used_bytes: used, quota_bytes: quota }: Space) =>
  quota === 0n ? 100n : (used * 100n) / quota

export function makeRoom({ quota_bytes: quota }: Space, admin: boolean) {
  const own = 'To make room, delete mail and empty Trash'
  if (quota >= MOST_BYTES) return `${own}.`
  return admin
    ? `${own}, or give it more room on the Admin page.`
    : `${own}, or ask an admin for more room.`
}
