// Each page's bar along the top: at phone width ☰, which opens the
// navigation's drawer (Drawer.tsx), then the page's title over the open
// mailbox's address, then the page's own actions. Wider, the navigation is
// beside the page, with its own toggle, and the bar has no ☰. A mode, such as
// selecting messages, puts its own title in their place, and its own button
// first, in ☰'s place at phone width; or, as
// the search field does at phone width, it takes the whole bar. Every
// bar is drawn in App's place for it, above the page, so a list's spans the
// list and the reader beside it as any other page's does.

import {
  createContext,
  useContext,
  useSyncExternalStore,
  type ReactNode,
  type Ref,
} from 'react'
import { createPortal } from 'react-dom'

import { IconButton } from './Buttons'

// A hook for whether a media query matches, rendered again as that changes.
// The query is made on first use.
export function mediaQueryHook(text: string): () => boolean {
  let query: MediaQueryList | undefined
  const list = () => (query ??= window.matchMedia(text))
  const watch = (changed: () => void) => {
    const media = list()
    media.addEventListener('change', changed)
    return () => media.removeEventListener('change', changed)
  }
  return function useMediaQuery() {
    return useSyncExternalStore(watch, () => list().matches)
  }
}

// Whether the page is at phone width, the breakpoint in styles.css
export const usePhone = mediaQueryHook('(max-width: 760px)')

// What App gives every page's bar
export const PageBar = createContext<{
  title: string
  address: string
  menu: () => void // what ☰ does: opens the drawer
  newer: boolean // the drawer holds the notice of a newer release
  slot: HTMLElement | null // where the bar is drawn
}>({ title: '', address: '', menu: () => {}, newer: false, slot: null })

// ☰, for the navigation's drawer, with a dot while a newer release is out
function MenuButton() {
  const page = useContext(PageBar)
  return (
    <span className="menu-button">
      <IconButton
        label="Menu"
        icon="menu"
        aria-description={page.newer ? 'An upgrade is available' : undefined}
        onClick={page.menu}
      />
      {page.newer && <span className="menu-dot" />}
    </span>
  )
}

export function AppBar({
  lead,
  title,
  bare = false,
  label,
  ref,
  children,
}: {
  lead?: ReactNode // a mode's button: first, in ☰'s place at phone width
  title?: string // a mode's own, in place of the page's title and address
  bare?: boolean // only the children, with no ☰ or title
  label?: string // a mode's bar is a toolbar of that name
  ref?: Ref<HTMLDivElement>
  children?: ReactNode
}) {
  const page = useContext(PageBar)
  const phone = usePhone()
  if (!page.slot) return null
  return createPortal(
    <div
      className="appbar"
      role={label ? 'toolbar' : undefined}
      aria-label={label}
      ref={ref}
    >
      {!bare && (
        <>
          {phone && lead === undefined && <MenuButton />}
          {lead}
          <div className="appbar-title">
            <strong>{title ?? page.title}</strong>
            {title === undefined && (
              <span data-testid="address">{page.address}</span>
            )}
          </div>
        </>
      )}
      {children}
    </div>,
    page.slot
  )
}
