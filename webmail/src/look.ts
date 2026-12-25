// The look of the webmail as one wasm, and the parts of it that an admin
// changes here: its names, its main colour and its logo. The rest stays as a
// controller set it. No browser code, so the e2e tests use it from Node.

import { IDL } from '@icp-sdk/core/candid'

type Role = { name: string; light: string; dark: string }
type Pictures = { light: string; dark: string }
type LookFile = { name: string; content: Uint8Array | number[] }

// The type Look of webmail-canister/webmail.did
export type Look = {
  name: string
  label: string
  tagline: string
  dark: boolean
  roles: Role[]
  families: { name: string; fonts: string }[]
  fonts: { family: string; file: string; weight: string; style: string }[]
  logo: [] | [Pictures & { alt: string }]
  background: [] | [Pictures & { fit: string }]
  icons: { file: string; sizes: string }[]
  apple_touch: [] | [string]
  files: LookFile[]
}

const texts = (...names: string[]) =>
  IDL.Record(Object.fromEntries(names.map((name) => [name, IDL.Text])))

const LookType = IDL.Record({
  name: IDL.Text,
  label: IDL.Text,
  tagline: IDL.Text,
  dark: IDL.Bool,
  roles: IDL.Vec(texts('name', 'light', 'dark')),
  families: IDL.Vec(texts('name', 'fonts')),
  fonts: IDL.Vec(texts('family', 'file', 'weight', 'style')),
  logo: IDL.Opt(texts('light', 'dark', 'alt')),
  background: IDL.Opt(texts('light', 'dark', 'fit')),
  icons: IDL.Vec(texts('file', 'sizes')),
  apple_touch: IDL.Opt(IDL.Text),
  files: IDL.Vec(IDL.Record({ name: IDL.Text, content: IDL.Vec(IDL.Nat8) })),
})

export const encodeLook = (look: Look): Uint8Array =>
  IDL.encode([LookType], [look])

export const decodeLook = (bytes: Uint8Array | number[]): Look =>
  IDL.decode([LookType], Uint8Array.from(bytes))[0] as unknown as Look

type Rgb = [number, number, number]

// Null for a colour that is not plain #rrggbb or #rgb
function rgb(colour: string): Rgb | null {
  const hex = /^#([0-9a-f]{3}|[0-9a-f]{6})$/i.exec(colour)?.[1]
  if (!hex) return null
  const full = hex.length === 3 ? [...hex].map((c) => c + c).join('') : hex
  return [0, 2, 4].map((i) => parseInt(full.slice(i, i + 2), 16)) as Rgb
}

const hex = (colour: Rgb): string =>
  `#${colour.map((c) => c.toString(16).padStart(2, '0')).join('')}`

const mixed = (from: Rgb, to: Rgb, part: number): string =>
  hex(from.map((c, i) => Math.round(c + (to[i] - c) * part)) as Rgb)

function luminance(colour: Rgb): number {
  const [r, g, b] = colour.map((c) =>
    c / 255 <= 0.04045 ? c / 255 / 12.92 : ((c / 255 + 0.055) / 1.055) ** 2.4
  )
  return 0.2126 * r + 0.7152 * g + 0.0722 * b
}

// Null when one of them is not a plain colour
export function contrast(a: string, b: string): number | null {
  const [one, other] = [rgb(a), rgb(b)]
  if (!one || !other) return null
  const [x, y] = [luminance(one), luminance(other)]
  return (Math.max(x, y) + 0.05) / (Math.min(x, y) + 0.05)
}

const READABLE = 4.5
const WHITE: Rgb = [255, 255, 255]
const BLACK: Rgb = [0, 0, 0]

// The roles that follow from the main colour: buttons, the text on them, and
// text in that colour, darker or lighter where it would be hard to read
function mainColour(colour: Rgb, roles: Role[]): Role[] {
  const action = hex(colour)
  const white = (contrast(action, '#ffffff') ?? 0) >= READABLE
  const both = (name: string, value: string) => ({
    name,
    light: value,
    dark: value,
  })
  const text = (theme: 'light' | 'dark') => {
    const behind = roles
      .filter(({ name }) =>
        ['surface', 'surface-raised', 'selected'].includes(name)
      )
      .map((role) => role[theme])
    for (let part = 0; part < 1; part += 0.05) {
      const tried = mixed(colour, theme === 'light' ? BLACK : WHITE, part)
      // One behind it that is not plain ends in black or white
      if (behind.every((b) => (contrast(tried, b) ?? 0) >= READABLE))
        return tried
    }
    return theme === 'light' ? '#000000' : '#ffffff'
  }
  return [
    both('action', action),
    both('action-hover', mixed(colour, white ? BLACK : WHITE, 0.2)),
    both('on-action', white ? '#ffffff' : '#000000'),
    { name: 'action-text', light: text('light'), dark: text('dark') },
  ]
}

// The main colour as a colour field takes it, #rrggbb; one that is not plain
// shows as grey
export function mainColourOf(look: Look): string {
  const action = look.roles.find(({ name }) => name === 'action')
  const colour = rgb(action?.light ?? '')
  return colour ? hex(colour) : '#808080'
}

const LOGO_TYPES: Record<string, string> = {
  'image/svg+xml': '.svg',
  'image/png': '.png',
  'image/jpeg': '.jpg',
  'image/webp': '.webp',
}
export const LOGO_ACCEPT = Object.keys(LOGO_TYPES).join(',')
// A page loads it each time, and all of a look's files have 1.5 MB together
const MAX_LOGO = 300 * 1024

// Why a file cannot be the logo, or ''
export function logoProblem(file: { type: string; size: number }): string {
  if (!(file.type in LOGO_TYPES))
    return 'Choose an SVG, PNG, JPEG or WebP picture.'
  return file.size > MAX_LOGO ? 'Choose a picture of up to 300 KB.' : ''
}

// The logo's file for a theme, with its type
export function logoOf(look: Look, theme: 'light' | 'dark') {
  const name = look.logo[0]?.[theme]
  const file = look.files.find((f) => f.name === name)
  if (!file) return null
  const ending = file.name.slice(file.name.lastIndexOf('.'))
  const type = Object.keys(LOGO_TYPES).find((t) => LOGO_TYPES[t] === ending)
  // .jpeg is the one other ending that the webmail takes for a logo
  return { type: type ?? 'image/jpeg', content: Uint8Array.from(file.content) }
}

// What an admin changed; what is left out stays
export type Changes = {
  name?: string
  label?: string
  tagline?: string
  colour?: string // #rrggbb
  logo?: { type: string; content: Uint8Array } | null // null: none
}

export function changed(look: Look, changes: Changes): Look {
  const { colour, logo } = changes
  const next: Look = {
    ...look,
    name: changes.name ?? look.name,
    label: changes.label ?? look.label,
    tagline: changes.tagline ?? look.tagline,
  }
  const main = colour && rgb(colour)
  if (main) {
    const roles = mainColour(main, look.roles)
    next.roles = [
      ...look.roles.filter((old) => !roles.some((r) => r.name === old.name)),
      ...roles,
    ]
  }
  if (logo === undefined) return next
  // The old logo's files go, but for one that something else shows too
  const used = [
    ...look.background.flatMap(({ light, dark }) => [light, dark]),
    ...look.icons.map(({ file }) => file),
    ...look.apple_touch,
  ]
  const old = look.logo.flatMap(({ light, dark }) => [light, dark])
  next.files = look.files.filter(
    (file) => !old.includes(file.name) || used.includes(file.name)
  )
  next.logo = []
  if (logo) {
    const end = LOGO_TYPES[logo.type]
    let file = `logo${end}`
    for (let n = 2; next.files.some((f) => f.name === file); n++)
      file = `logo-${n}${end}`
    next.files = [...next.files, { name: file, content: logo.content }]
    next.logo = [{ light: file, dark: file, alt: '' }]
  }
  return next
}
