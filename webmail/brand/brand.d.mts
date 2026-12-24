// Types for brand.mjs, which stays plain JavaScript so deployments can run it
// with Node.js alone

export type Logo = { light: string; dark: string; alt: string }
export type Background = {
  light: string
  dark: string
  fit: 'cover' | 'contain'
}
export type Icon = { href: string; type: string; sizes: string | null }
export type Brand = {
  name: string
  label: string
  tagline: string
  logo: Logo | null
  background: Background | null
  dark: boolean // whether it has a dark theme, which a member can choose
  icons: Icon[]
  appleTouch: string | null
}
export type Font = {
  family: string
  file: string
  weight?: string | number
  style?: string
}
export type Loaded = {
  brand: Brand
  style: {
    roles: Record<string, { light: string; dark: string }>
    families: Record<string, string>
    fonts: Font[]
  }
  outputs: Map<string, Buffer | string>
  warnings: string[]
}
export type Settings = {
  backend: string
  network: 'ic' | 'local'
  derivationOrigin: string | null
}

export class BrandError extends Error {}
export const TYPES: Record<string, string>
export function contrast(a: string, b: string): number | null
export function loadBrand(folder: string | undefined): Loaded
export function checkSettings(options: {
  backend?: string
  network?: string
  origin?: string
}): Settings
export function settingsJson(loaded: Loaded, settings: Settings): string
export function lookArgument(loaded: Loaded): string
export function settingsArgument(
  loaded: Loaded,
  options: {
    backend?: string
    network?: string
    customDomains?: string[]
    mailDomain?: string
  }
): string
export function writeWebmail(options: {
  dist: string
  out: string
  brand?: string
  backend?: string
  network?: string
  origin?: string
  customDomains?: string[]
}): Loaded
