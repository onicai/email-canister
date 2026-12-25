// Where an admin changes the webmail's names, main colour and logo. The
// webmail keeps its look itself, as one wasm; the backend passes a change on
// to it. A deployment whose webmail is not one shows nothing here.

import { useEffect, useMemo, useRef, useState } from 'react'

import { errorText, type Backend } from './api'
import { dataUrl } from './Background'
import { ChangeForm } from './Busy'
import { IconButton } from './Buttons'
import {
  changed,
  decodeLook,
  encodeLook,
  LOGO_ACCEPT,
  logoOf,
  logoProblem,
  mainColourOf,
  type Changes,
  type Look,
} from './look'
import { useDark } from './theme'
import { reload } from './Update'

export function LookEditor({ backend }: { backend: Backend }) {
  const [look, setLook] = useState<Look | null>(null)
  const [error, setError] = useState('')

  useEffect(() => {
    let shown = true
    backend.admin_look().then(
      ([bytes]) => {
        if (shown && bytes) setLook(decodeLook(bytes))
      },
      (e) => {
        if (shown) setError(errorText(e))
      }
    )
    return () => {
      shown = false
    }
  }, [backend])

  if (!look && !error) return null
  return (
    <section aria-label="Look">
      <h3>Look</h3>
      {error && (
        <p className="error" role="alert">
          {error}
        </p>
      )}
      {look && <LookForm backend={backend} look={look} />}
    </section>
  )
}

function LookForm({ backend, look }: { backend: Backend; look: Look }) {
  const [label, setLabel] = useState(look.label)
  const [name, setName] = useState(look.name)
  const [tagline, setTagline] = useState(look.tagline)
  const [colour, setColour] = useState(mainColourOf(look))
  // Undefined while the logo stays as it is, null to have none
  const [logo, setLogo] = useState<Changes['logo']>()
  const [error, setError] = useState('')
  const [saving, setSaving] = useState(false)
  const [saved, setSaved] = useState(false)
  const file = useRef<HTMLInputElement>(null)
  // What the fields are compared with: what they showed when the page opened or
  // last saved. Never what somebody else changed since, which they do not show.
  const known = useRef(look)
  const dark = useDark()

  const shown = useMemo(() => {
    const picture =
      logo === undefined ? logoOf(look, dark ? 'dark' : 'light') : logo
    return picture && dataUrl(picture.content, picture.type)
  }, [logo, look, dark])

  const choose = async (picked: File | undefined) => {
    if (!picked) return
    const problem = logoProblem(picked)
    setError(problem)
    if (problem) return
    try {
      const content = new Uint8Array(await picked.arrayBuffer())
      setLogo({ type: picked.type, content })
    } catch {
      setError('This file could not be read.')
    }
  }

  const save = async () => {
    setError('')
    setSaved(false)
    setSaving(true)
    try {
      // On what is there now, and only what changed here: a controller may
      // have given it other parts since this page opened
      const [now] = await backend.admin_look()
      if (!now) throw new Error('The look cannot be changed here any more.')
      const other = (value: string, before: string) =>
        value.trim() === before.trim() ? undefined : value.trim()
      const changes: Changes = {
        name: other(name, known.current.name),
        label: other(label, known.current.label),
        tagline: other(tagline, known.current.tagline),
        colour: other(colour, mainColourOf(known.current)),
        logo,
      }
      await backend.admin_set_look(
        encodeLook(changed(decodeLook(now), changes))
      )
      known.current = changed(known.current, changes)
    } catch (e) {
      setError(errorText(e))
      setSaving(false)
      return
    }
    // The page has its look from when it loaded
    if (reload()) return
    setSaving(false)
    setSaved(true)
  }

  return (
    <ChangeForm onSubmit={save}>
      {/* What is typed while it saves would be lost with the reload */}
      <fieldset className="controls" aria-label="The look" disabled={saving}>
        <p className="hint">What everyone sees who opens this webmail.</p>
        <label className="row">
          Name
          <input
            required
            maxLength={100}
            value={label}
            onChange={(e) => setLabel(e.target.value)}
          />
        </label>
        <label className="row">
          Line below it, before signing in
          <input
            maxLength={100}
            value={tagline}
            onChange={(e) => setTagline(e.target.value)}
          />
        </label>
        <label className="row">
          Name of the browser tab
          <input
            required
            maxLength={100}
            value={name}
            onChange={(e) => setName(e.target.value)}
          />
        </label>
        <label className="row">
          Main colour
          <input
            type="color"
            value={colour}
            onChange={(e) => setColour(e.target.value)}
          />
        </label>
        <div className="row">
          <span>Logo</span>
          {shown ? (
            <img className="logo" src={shown} alt="The logo" />
          ) : (
            <span className="hint">None</span>
          )}
          <IconButton
            label="Choose a logo"
            icon="image"
            onClick={() => file.current?.click()}
          />
          {shown && (
            <IconButton
              label="Remove the logo"
              icon="trash"
              onClick={() => setLogo(null)}
            />
          )}
          <input
            ref={file}
            type="file"
            aria-label="Logo"
            accept={LOGO_ACCEPT}
            hidden
            onChange={(e) => {
              choose(e.target.files?.[0])
              e.target.value = ''
            }}
          />
          <IconButton
            type="submit"
            label="Save the look"
            icon="check"
            variant="primary"
          />
        </div>
        {saved && (
          <p className="hint" role="status">
            Saved. It shows once this page is loaded again.
          </p>
        )}
        {error && (
          <p className="error" role="alert">
            {error}
          </p>
        )}
      </fieldset>
    </ChangeForm>
  )
}
