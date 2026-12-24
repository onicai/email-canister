// This deployment's settings, from /settings.json, which brand/brand.mjs
// writes. The same build serves every deployment, so nothing here is compiled
// in. main.tsx reads the file before it shows the app: no module may use the
// settings while it is itself being loaded.

import type {
  Background,
  Brand,
  Settings as Deployment,
} from '../brand/brand.mjs'

export type { Background, Brand }

// derivationOrigin: principals depend on it. Changing it after onboarding locks everyone out.
export type Settings = Deployment & { brand: Brand }

const text = (value: unknown): value is string => typeof value === 'string'

function valid(value: unknown): value is Settings {
  const s = value as Settings | null
  const logo = s?.brand?.logo
  const background = s?.brand?.background
  return (
    text(s?.backend) &&
    s.backend.length > 0 &&
    (s.network === 'ic' || s.network === 'local') &&
    (s.derivationOrigin === null || text(s.derivationOrigin)) &&
    text(s.brand?.name) &&
    text(s.brand.label) &&
    text(s.brand.tagline) &&
    typeof s.brand.dark === 'boolean' &&
    Array.isArray(s.brand.icons) &&
    s.brand.icons.every(
      (icon) =>
        text(icon?.href) &&
        text(icon.type) &&
        (icon.sizes === null || text(icon.sizes))
    ) &&
    (s.brand.appleTouch === null || text(s.brand.appleTouch)) &&
    (logo === null ||
      (text(logo?.light) && text(logo.dark) && text(logo.alt))) &&
    (background === null ||
      (text(background?.light) &&
        text(background.dark) &&
        (background.fit === 'cover' || background.fit === 'contain')))
  )
}

// A request the server does not answer ends after this
export const ANSWER_MS = 15_000

// The file as the server has it now, or null when it has none. Fails when the
// server gives no usable answer.
export async function fetchSettings(
  cache: RequestCache
): Promise<string | null> {
  const response = await fetch('/settings.json', {
    cache,
    signal: AbortSignal.timeout(ANSWER_MS),
  })
  if (response.status === 404) return null
  if (!response.ok) throw new Error(`settings: HTTP ${response.status}`)
  return response.text()
}

function parse(json: string | null): Settings | null {
  try {
    const value: unknown = JSON.parse(json ?? '')
    return valid(value) ? value : null
  } catch {
    return null
  }
}

// The file this page runs with: null when the server has none, undefined until
// it is read
export let settingsText: string | null | undefined

// Null until read, and when the page was deployed without running brand.mjs
export let settings: Settings | null = null

// Fails when the server gives no usable answer
export async function loadSettings(): Promise<void> {
  settingsText = await fetchSettings('default')
  settings = parse(settingsText)
}

// For modules that run only once the app has checked settings exist
export function deployment(): Settings {
  if (!settings) throw new Error('This webmail is not configured')
  return settings
}
