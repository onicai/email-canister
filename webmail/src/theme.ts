// Whether the webmail is light or dark: as the system is set, the default,
// or the member's own choice, which the canister keeps for them (mail_theme).
// A choice is set on the root element as data-theme, which brand.css and
// styles.css follow; without one they follow prefers-color-scheme. A brand
// with no dark theme (brand.json) offers no choice, and stays light on one
// made before. This browser keeps a copy of the last choice, set at start-up
// so that the page does not first show the other theme; the stored choice
// wins once read, and signing out goes back to the system's.

import { useCallback, useEffect, useSyncExternalStore } from 'react'

import type { Backend } from './api'
import { settings } from './settings'
import { store, stored } from './storage'

export type Theme = 'system' | 'light' | 'dark'

// In the canister's numbering: 0 the system's, 1 light, 2 dark
export const THEMES: readonly Theme[] = ['system', 'light', 'dark']

const KEY = 'theme'

const systemDark = () => window.matchMedia('(prefers-color-scheme: dark)')
const changed = new Set<() => void>()
let current: Theme = 'system'

// Whether the brand has a dark theme to choose
export const hasDarkTheme = () => settings?.brand.dark === true

export function applyTheme(theme: Theme): void {
  current = theme
  const root = document.documentElement
  if (theme === 'system' || !hasDarkTheme()) delete root.dataset.theme
  else root.dataset.theme = theme
  store(KEY, theme)
  changed.forEach((listener) => listener())
}

// Set before the deployment's settings are read; startTheme then drops a choice
// that the brand has no dark theme for
const kept = stored(KEY)
if (kept === 'light' || kept === 'dark') {
  current = kept
  document.documentElement.dataset.theme = kept
}
export const startTheme = () => applyTheme(current)

// Whether the page shows its dark theme now. As the system is set, a brand
// with no dark theme still swaps its logo and picture, as it did before
// there was a choice.
export function isDark(): boolean {
  if (current === 'system' || !hasDarkTheme()) return systemDark().matches
  return current === 'dark'
}

const subscribe = (listener: () => void) => {
  const media = systemDark()
  media.addEventListener('change', listener)
  changed.add(listener)
  return () => {
    media.removeEventListener('change', listener)
    changed.delete(listener)
  }
}

// Whether the page shows its dark theme, rendered again as that changes,
// by the member's choice or the system's setting
export function useDark(): boolean {
  return useSyncExternalStore(subscribe, isDark)
}

// Whether the system is set to dark, whatever the member chose: a canvas
// draws an SVG's own dark rules by it (Background.tsx)
export function isSystemDark(): boolean {
  return systemDark().matches
}
export function useSystemDark(): boolean {
  return useSyncExternalStore(subscribe, isSystemDark)
}

// The choice, rendered again as it changes
export function useTheme(): Theme {
  return useSyncExternalStore(subscribe, () => current)
}

// The choices made in this page, and their writes, one after another, across
// sign-ins: a read of the stored choice waits for the writes before it, and
// gives way to a choice made since it started
let made = 0
let writes: Promise<void> = Promise.resolve()

// Back to the system's, at sign-out, for whoever signs in next: a read of the
// last person's choice still on its way gives way to it
export function resetTheme(): void {
  made += 1
  applyTheme('system')
}

// The signed-in member's choice, read once per sign-in, and the way to change
// it: shown at once, then stored. The last choice made is the one shown and
// kept. The promise fails when it could not be stored; the page keeps showing
// it until the next load.
export function useThemeChoice(
  backend: Backend | null
): [Theme, (next: Theme) => Promise<void>] {
  const theme = useTheme()
  useEffect(() => {
    if (!backend) return
    let live = true
    const before = made
    writes
      .then(() => backend.mail_theme())
      .then(
        (number) => {
          if (live && made === before)
            applyTheme(THEMES[Number(number)] ?? 'system')
        },
        () => {} // this browser's copy stays
      )
    return () => {
      live = false
    }
  }, [backend])
  const choose = useCallback(
    (next: Theme) => {
      if (!backend) return Promise.resolve()
      made += 1
      applyTheme(next)
      const saved = writes.then(() =>
        backend.mail_theme_set(BigInt(THEMES.indexOf(next)))
      )
      writes = saved.catch(() => {})
      return saved
    },
    [backend]
  )
  return [theme, choose]
}
