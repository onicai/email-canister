// The picture behind the panels: the one the person chose, or else the
// deployment's (brand.json's "background"). With one, the page is a rounded,
// see-through panel over it. Wider than a phone, the picture fills only the
// page's area, beside the navigation and below the bar, which keep their own
// surfaces; on a phone it fills the window, and the bar along the top lies
// on it with no surface of its own (styles.css, .app.wallpaper).

import {
  useCallback,
  useEffect,
  useMemo,
  useRef,
  useState,
  useSyncExternalStore,
  type CSSProperties,
} from 'react'

import type { Backend, StoredBackground } from './api'
import { deployment, type Background } from './settings'
import { isSystemDark, useDark, useSystemDark } from './theme'

// What the person chose: the deployment's picture, none, or their own image,
// shown from a data: URL of the image's checked bytes, which the page's
// Content-Security-Policy allows (img-src has data:, not blob:)
export type Choice =
  | { kind: 'default' }
  | { kind: 'none' }
  | { kind: 'image'; url: string }

export function backgroundOf(choice: Choice): Background | null {
  if (choice.kind === 'none') return null
  if (choice.kind === 'image')
    return { light: choice.url, dark: choice.url, fit: 'cover' }
  return deployment().brand.background
}

// Below this mean luminance, white text reads better on the picture than
// black: where the two have the same contrast, about 4.6:1
const DARK = 0.18

// The picture, once loaded, for its pixels to be measured
function useLoadedImage(url: string | undefined): HTMLImageElement | null {
  const [loaded, setLoaded] = useState<{
    url: string
    image: HTMLImageElement
  } | null>(null)
  useEffect(() => {
    if (!url) return
    let current = true
    const image = new Image()
    image.onload = () => {
      if (current) setLoaded({ url, image })
    }
    image.src = url
    return () => {
      current = false
    }
  }, [url])
  return loaded && loaded.url === url ? loaded.image : null
}

// The window's size, which decides where the picture lies under the text:
// a string, so that it stays the same while the size does
const subscribeResize = (changed: () => void) => {
  window.addEventListener('resize', changed)
  return () => window.removeEventListener('resize', changed)
}
const windowSize = () => `${window.innerWidth}x${window.innerHeight}`

// The height of the bar along the top (styles.css, .appbar)
const BAR = 48
// The longest side of the copy of a whole picture that is measured
const RASTER = 512

// A copy of the whole picture, drawn at its own shape with its longest side
// at most RASTER, once per picture: a phone's window resizes as its address
// bar shows and hides. Drawn again when the system's colour scheme changes:
// a canvas draws an SVG's own dark rules by the system's setting, where the
// page shows them by the member's theme, so a theme chosen against the
// system's is measured as the system's for such an SVG. Null when it cannot
// be drawn.
const copies = new WeakMap<
  HTMLImageElement,
  { dark: boolean; copy: HTMLCanvasElement | null }
>()
function wholeCopy(image: HTMLImageElement): HTMLCanvasElement | null {
  const dark = isSystemDark()
  const kept = copies.get(image)
  if (kept && kept.dark === dark) return kept.copy
  const { naturalWidth: w, naturalHeight: h } = image
  const k = Math.min(1, RASTER / Math.max(w, h))
  const copy = document.createElement('canvas')
  copy.width = Math.max(1, Math.round(w * k))
  copy.height = Math.max(1, Math.round(h * k))
  const context = copy.getContext('2d')
  context?.drawImage(image, 0, 0, copy.width, copy.height)
  copies.set(image, { dark, copy: context ? copy : null })
  return context ? copy : null
}

// The mean relative luminance of a part of the window, as the picture fills
// it and is centred (background-size: cover), from a copy a few pixels
// across; null when it cannot be read, as for an SVG with only a viewBox in
// a browser that gives it no size (Chromium gives it one of the viewBox's
// shape, which cover scales as CSS does). The picture comes from this page's
// own origin (the brand's files, or a data: URL), so its pixels can be read.
type Area = { x: number; y: number; width: number; height: number }

function luminance(
  image: HTMLImageElement,
  part: Area,
  W: number,
  H: number
): number | null {
  const { naturalWidth: w, naturalHeight: h } = image
  const canvas = document.createElement('canvas')
  canvas.width = 16
  canvas.height = 16
  const context = canvas.getContext('2d')
  if (!context || !w || !h || part.width <= 0 || part.height <= 0) return null
  const scale = Math.max(W / w, H / h)
  // Where the window's left edge and top lie on the picture
  const left = (w * scale - W) / 2 / scale
  const top = (h * scale - H) / 2 / scale
  // A transparent part shows the page's own surface behind it; white if the
  // canvas does not take that colour's notation
  context.fillStyle = '#fff'
  context.fillStyle = getComputedStyle(document.body).backgroundColor
  context.fillRect(0, 0, 16, 16)
  try {
    // The part is cut from a copy of the whole picture, drawn at its own
    // shape first: a browser draws nothing of a part cut from an SVG without
    // a size of its own, such as a logo's mark
    const copy = wholeCopy(image)
    if (copy === null) return null
    // The copy's own scale on each axis, as its size is whole pixels
    const kx = copy.width / w
    const ky = copy.height / h
    context.drawImage(
      copy,
      (left + part.x / scale) * kx,
      (top + part.y / scale) * ky,
      (part.width / scale) * kx,
      (part.height / scale) * ky,
      0,
      0,
      16,
      16
    )
    const { data } = context.getImageData(0, 0, 16, 16)
    let sum = 0
    for (let i = 0; i < data.length; i += 4) {
      const [r, g, b] = [data[i], data[i + 1], data[i + 2]].map((c) => {
        const v = c / 255
        return v <= 0.04045 ? v / 12.92 : ((v + 0.055) / 1.055) ** 2.4
      })
      sum += 0.2126 * r + 0.7152 * g + 0.0722 * b
    }
    return sum / (data.length / 4)
  } catch {
    return null
  }
}

// The picture's tone under the bar along the top of a phone's window, the
// one place text lies straight on it. Light text goes on a dark picture,
// dark text on a light one; where it cannot be measured, it is mixed and the
// brand's ink keeps its halo.
function tone(
  image: HTMLImageElement,
  size: string
): 'dark' | 'light' | 'mixed' {
  const [W, H] = size.split('x').map((n) => Math.max(1, Number(n)))
  const measured = luminance(
    image,
    { x: 0, y: 0, width: W, height: Math.min(H, BAR) },
    W,
    H
  )
  return measured === null ? 'mixed' : measured < DARK ? 'dark' : 'light'
}

// The class and variables .app takes for a background, or none without one;
// with phone, the picture's tone under the bar too. The URLs are the brand's
// own paths, which brand.mjs allows only in plain characters, or data: URLs
// in base64, so a quote cannot end the url() early.
export function useWallpaper(
  background: Background | null,
  phone: boolean
): {
  className: string
  style?: CSSProperties
} {
  const dark = useDark()
  const systemDark = useSystemDark()
  const size = useSyncExternalStore(subscribeResize, windowSize)
  const image = useLoadedImage(
    phone && background?.fit === 'cover'
      ? dark
        ? background.dark
        : background.light
      : undefined
  )
  const measured = useMemo(
    () => (image ? tone(image, size) : undefined),
    // The scheme too: a transparent part shows the page's surface, which
    // changes with it even when the picture does not (luminance reads it);
    // and the system's, by which an SVG is drawn (wholeCopy)
    // eslint-disable-next-line react-hooks/exhaustive-deps
    [image, size, dark, systemDark]
  )
  const light = background?.light
  const darkUrl = background?.dark
  // A picture's data: URL is large: its style is made once
  const style = useMemo(
    () =>
      ({
        '--wallpaper-light': `url("${light}")`,
        '--wallpaper-dark': `url("${darkUrl}")`,
      }) as CSSProperties,
    [light, darkUrl]
  )
  if (!background) return { className: '' }
  return {
    className: ['wallpaper', background.fit, measured && `on-${measured}`]
      .filter(Boolean)
      .join(' '),
    style,
  }
}

// The pictures a person can upload, and the most the canister keeps of one
export const UPLOAD_TYPES = ['image/jpeg', 'image/png', 'image/webp']
const MAX_BYTES = 1024 * 1024
// The longest side kept: enough for a large screen
const MAX_SIDE = 2560
// The shortest longest side tried, when a picture does not fit at a larger one
const MIN_SIDE = 320
// A file larger than this is not even decoded
const MAX_FILE = 40 * 1024 * 1024

// The type a picture's first bytes say it is, of those a person can upload,
// for a file whose browser gives it none of them: the canister checks the
// same bytes
function sniffedType(head: Uint8Array): string {
  const starts = (bytes: number[], at = 0) =>
    bytes.every((b, i) => head[at + i] === b)
  if (starts([0xff, 0xd8, 0xff])) return 'image/jpeg'
  if (starts([0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a]))
    return 'image/png'
  // "RIFF", a length, then "WEBP"
  if (starts([0x52, 0x49, 0x46, 0x46]) && starts([0x57, 0x45, 0x42, 0x50], 8))
    return 'image/webp'
  return ''
}

// The picture as it is stored: scaled to at most MAX_SIDE on its longest
// side and encoded again as JPEG, which also leaves out what the file says
// besides its pixels, such as where a photo was taken. Lower qualities are
// tried until it fits in MAX_BYTES, then smaller sizes, each three quarters
// of the one before, at the lower qualities.
export async function prepareImage(file: File): Promise<Blob> {
  // A file whose browser gives no type, or a general one such as
  // application/octet-stream, is known by its first bytes
  let type = file.type
  if (!UPLOAD_TYPES.includes(type)) {
    try {
      type = sniffedType(new Uint8Array(await file.slice(0, 12).arrayBuffer()))
    } catch {
      throw new Error('This file could not be read as a picture.')
    }
  }
  if (!UPLOAD_TYPES.includes(type))
    throw new Error('Choose a JPEG, PNG or WebP picture.')
  if (file.size > MAX_FILE)
    throw new Error('This picture is too large: choose one under 40 MB.')
  let bitmap: ImageBitmap
  try {
    bitmap = await createImageBitmap(file)
  } catch {
    throw new Error('This file could not be read as a picture.')
  }
  try {
    const canvas = document.createElement('canvas')
    const context = canvas.getContext('2d')
    if (!context) throw new Error('This browser cannot prepare the picture.')
    let scale = Math.min(1, MAX_SIDE / Math.max(bitmap.width, bitmap.height))
    // At a smaller size, only the qualities below what fitted no larger one
    let qualities = [0.85, 0.75, 0.6, 0.45]
    for (;;) {
      canvas.width = Math.max(1, Math.round(bitmap.width * scale))
      canvas.height = Math.max(1, Math.round(bitmap.height * scale))
      // A transparent picture lies on white, as JPEG has no transparency
      context.fillStyle = '#fff'
      context.fillRect(0, 0, canvas.width, canvas.height)
      context.drawImage(bitmap, 0, 0, canvas.width, canvas.height)
      for (const quality of qualities) {
        const blob = await new Promise<Blob | null>((resolve) =>
          canvas.toBlob(resolve, 'image/jpeg', quality)
        )
        if (blob && blob.size <= MAX_BYTES) return blob
      }
      // A picture this small always fits, unless the browser cannot encode
      if (Math.max(canvas.width, canvas.height) <= MIN_SIDE)
        throw new Error('This picture could not be made small enough to keep.')
      scale *= 0.75
      qualities = [0.6, 0.45]
    }
  } finally {
    bitmap.close()
  }
}

// What a choice saves: a picture of their own is the prepared image
export type NewChoice =
  | { kind: 'default' }
  | { kind: 'none' }
  | { kind: 'image'; image: Blob }

const KINDS = { default: 0n, none: 1n, image: 2n } as const

// A picture's bytes as a data: URL, in base64: the page's
// Content-Security-Policy allows no blob:
export function dataUrl(bytes: Uint8Array, mime: string): string {
  let text = ''
  for (let i = 0; i < bytes.length; i += 0x8000)
    text += String.fromCharCode(...bytes.subarray(i, i + 0x8000))
  return `data:${mime};base64,${btoa(text)}`
}

// The stored choice as the webmail shows it. A picture is shown only as one
// of the types the canister takes, from its own bytes.
function shownChoice(stored: StoredBackground): Choice {
  if (stored.kind === KINDS.none) return { kind: 'none' }
  if (stored.kind === KINDS.image && UPLOAD_TYPES.includes(stored.mime)) {
    return {
      kind: 'image',
      url: dataUrl(new Uint8Array(stored.data), stored.mime),
    }
  }
  return { kind: 'default' }
}

// The signed-in person's choice, read once per sign-in, the default until it
// is read or when it cannot be; and the way to change it, which stores it
// first. A choice made before the first read arrives wins over that read.
export function useBackgroundChoice(
  backend: Backend | null
): [Choice, (next: NewChoice) => Promise<void>] {
  const [shown, setShown] = useState<{
    backend: Backend | null
    choice: Choice
  }>({ backend, choice: { kind: 'default' } })
  // Another sign-in starts from the default, rather than the last person's
  if (shown.backend !== backend)
    setShown({ backend, choice: { kind: 'default' } })
  // Each sign-in's own: the choices it has stored, so that a first read
  // started before one is dropped; and its choices still being stored, one
  // after another, so that the last one made is the one both shown and kept.
  // Another sign-in's choices neither drop its read nor wait before its own.
  const sessions = useRef(
    new WeakMap<Backend, { made: number; queue: Promise<void> }>()
  )
  const session = useCallback((of: Backend) => {
    let found = sessions.current.get(of)
    if (!found) {
      found = { made: 0, queue: Promise.resolve() }
      sessions.current.set(of, found)
    }
    return found
  }, [])
  useEffect(() => {
    if (!backend) return
    let current = true
    const before = session(backend).made
    backend.mail_background().then(
      (stored) => {
        if (current && session(backend).made === before)
          setShown({ backend, choice: shownChoice(stored) })
      },
      () => {} // the default stays
    )
    return () => {
      current = false
    }
  }, [backend, session])
  const store = useCallback(
    async (next: NewChoice) => {
      if (!backend) return
      const image =
        next.kind === 'image'
          ? new Uint8Array(await next.image.arrayBuffer())
          : new Uint8Array()
      await backend.mail_background_set({
        kind: KINDS[next.kind],
        mime: next.kind === 'image' ? next.image.type : '',
        data: image,
      })
      session(backend).made += 1
      setShown((now) =>
        now.backend === backend
          ? {
              backend,
              choice:
                next.kind === 'image'
                  ? { kind: 'image', url: dataUrl(image, next.image.type) }
                  : next,
            }
          : now
      )
    },
    [backend, session]
  )
  const choose = useCallback(
    (next: NewChoice) => {
      if (!backend) return Promise.resolve()
      const own = session(backend)
      const stored = own.queue.then(() => store(next))
      own.queue = stored.catch(() => {})
      return stored
    },
    [backend, session, store]
  )
  return [shown.choice, choose]
}
