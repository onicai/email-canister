// The warning that a mailbox is about to be full, above every page of it, for
// all its members: from 80% on, where a member can close it in this browser,
// and again from 95% on, where it stays until there is room.

import { useEffect, useState } from 'react'

import type { MailboxInfo } from './api'
import { IconButton } from './Buttons'
import { formatBytes } from './format'
import { Icon } from './Icon'
import { makeRoom, percentFull } from './quota'
import { store, stored } from './storage'

const WARN_PERCENT = 80n
const LAST_PERCENT = 95n
// Give it the mailbox and the member as its key: it reads once whether they
// closed it
export function FullNotice({
  mailbox,
  principal,
  admin,
}: {
  mailbox: MailboxInfo
  principal: string
  admin: boolean
}) {
  const key = `full:${principal}:${mailbox.local}`
  const [closed, setClosed] = useState(() => stored(key) === 'closed')
  const percent = percentFull(mailbox)
  const room = percent < WARN_PERCENT
  const last = percent >= LAST_PERCENT

  const close = (value: boolean) => {
    store(key, value ? 'closed' : '')
    setClosed(value)
  }
  // Below 80% again, the next time it fills up warns again
  useEffect(() => {
    if (room && closed) close(false)
  })

  // The live region stays on the page, so that its text is announced
  return (
    <div role="status" data-testid="full-notice">
      {!room && (last || !closed) && (
        <div className={last ? 'full-notice last' : 'full-notice'}>
          <Icon name="quota" />
          <p>
            <strong>
              {percent >= 100n
                ? 'This mailbox is full'
                : `This mailbox is ${percent}% full`}
            </strong>{' '}
            ({formatBytes(mailbox.used_bytes)} of{' '}
            {formatBytes(mailbox.quota_bytes)}).{' '}
            {percent >= 100n
              ? 'New mail is refused, and nothing can be sent.'
              : last
                ? // As a message that is larger than the room left already is
                  'Mail that does not fit in the room left is refused, and cannot be sent.'
                : 'Once it is full, new mail is refused and nothing can be sent.'}{' '}
            {makeRoom(mailbox, admin)}
          </p>
          {!last && (
            <IconButton
              variant="bare"
              label="Close"
              icon="close"
              onClick={() => close(true)}
            />
          )}
        </div>
      )}
    </div>
  )
}
