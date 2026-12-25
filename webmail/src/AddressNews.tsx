// Tells every user of a web address that the webmail got: whoever answers
// there could act as the people who sign in, so one that nobody expected has
// to be seen. Each person closes a notice for themselves, in this browser.

import { useState } from 'react'

import type { AddressNews } from './api'
import { IconButton } from './Buttons'
import { stored, store } from './storage'

// The time of the last address whose notice this person closed
const keyOf = (principal: string) => `addresses:${principal}`

const day = (ns: bigint) =>
  new Date(Number(ns / 1_000_000n)).toLocaleDateString(undefined, {
    dateStyle: 'long',
  })

export function AddressNotice({
  news,
  principal,
}: {
  news: AddressNews[]
  principal: string
}) {
  const [closed, setClosed] = useState(() => {
    const kept = stored(keyOf(principal)) ?? ''
    return /^\d+$/.test(kept) ? BigInt(kept) : 0n
  })
  const open = news.filter((one) => one.added_ns > closed)
  if (open.length === 0) return null
  const close = () => {
    const last = open.reduce(
      (newest, one) => (one.added_ns > newest ? one.added_ns : newest),
      closed
    )
    store(keyOf(principal), String(last))
    setClosed(last)
  }
  return (
    <section className="address-news" aria-label="New web addresses">
      <div>
        {open.map((one) => (
          <p key={`${one.address} ${one.added_ns}`}>
            {one.removed
              ? 'This webmail had a new web address, which is removed again'
              : 'This webmail has a new web address'}
            : <strong>{one.address}</strong>, added on {day(one.added_ns)}
            {one.added_by.length > 0 && ` by ${one.added_by[0]}`}.
          </p>
        ))}
        <p>
          If you did not expect this, do not sign in there, and tell your
          administrator.
        </p>
      </div>
      <IconButton
        className="bare"
        label="Close this notice"
        icon="close"
        onClick={close}
      />
    </section>
  )
}
