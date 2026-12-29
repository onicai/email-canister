import { useEffect, useMemo, useRef, useState } from 'react'

import {
  errorText,
  jsonSize,
  MAX_ENCODED_BYTES,
  mailbox,
  type Attachment,
  type Backend,
  type MailboxInfo,
} from './api'
import { Spinner } from './Busy'
import { IconButton } from './Buttons'
import { Icon } from './Icon'
import { MessageBody } from './MessageBody'
import { frameBody, htmlMessage, textToHtml } from './mime'

// Held in memory only, so a draft survives signing in again but not a reload
export type Draft = {
  // The local part of the mailbox it is sent from: the one it was started in,
  // also when it reopens after a new sign-in that lists other mailboxes first
  from: string
  to?: string
  cc?: string
  bcc?: string
  subject?: string
  body?: string
  files?: File[]
  // Which of the two is sent: the text, or the HTML email's source, pasted
  // or opened from a file. Each keeps what it holds while the other is shown.
  format?: Format
  html?: string
  clientId?: string
}

type Format = 'text' | 'html'

// At phone width the window always fills the screen
type Size = 'normal' | 'minimised' | 'full'

function addresses(text: string): string[] {
  return text.split(/[,;\s]+/).filter(Boolean)
}

// As the backend counts it: the content in base64
function encodedSize(attachment: File): number {
  return Math.ceil(attachment.size / 3) * 4 + jsonSize(attachment.name)
}

// Files are told apart by name and size: the browser gives no path
const fileKey = (file: File) => `${file.name} ${file.size}`

export function Compose({
  backend,
  mailboxes,
  draft,
  onChange,
  onClose,
  onSent,
}: {
  backend: Backend
  mailboxes: MailboxInfo[] // the ones it can be sent from
  draft: Draft
  onChange: (draft: Draft) => void
  onClose: () => void
  onSent: (from: string, clientId: string) => void
}) {
  const [from, setFrom] = useState(draft.from)
  const [to, setTo] = useState(draft.to ?? '')
  const [cc, setCc] = useState(draft.cc ?? '')
  const [bcc, setBcc] = useState(draft.bcc ?? '')
  const [subject, setSubject] = useState(draft.subject ?? '')
  const [body, setBody] = useState(draft.body ?? '')
  const [files, setFiles] = useState<File[]>(draft.files ?? [])
  const [format, setFormat] = useState<Format>(draft.format ?? 'text')
  const [html, setHtml] = useState(draft.html ?? '')
  // The HTML email shown as its recipients will see it, in place of its source
  const [preview, setPreview] = useState(false)
  const [size, setSize] = useState<Size>('normal')
  const [sending, setSending] = useState(false)
  const [error, setError] = useState('')
  // The same id across retries of this draft, also from another of the
  // person's mailboxes, which the canister refuses: a lost reply cannot send
  // twice
  const [clientId] = useState(() => draft.clientId ?? crypto.randomUUID())
  // The file picker, which Attach opens
  const picker = useRef<HTMLInputElement>(null)
  // The picker for an HTML file, which fills the HTML email's source
  const htmlPicker = useRef<HTMLInputElement>(null)
  // The latest HTML file picked, by number: only it may become the message.
  // While it is read, the message stays as it is: it cannot be edited, and
  // Send waits.
  const picks = useRef(0)
  const [reading, setReading] = useState(false)
  // Why the last HTML file picked was not taken, apart from a send's error,
  // until the message changes or another is picked
  const [pickError, setPickError] = useState('')

  useEffect(() => {
    onChange({
      from,
      to,
      cc,
      bcc,
      subject,
      body,
      files,
      format,
      html,
      clientId,
    })
  }, [
    onChange,
    from,
    to,
    cc,
    bcc,
    subject,
    body,
    files,
    format,
    html,
    clientId,
  ])

  const listed = mailboxes.some((m) => m.local === from)
  // The HTML email goes as it is, but for a browser's saved-from mark
  const htmlBody = useMemo(
    () => (format === 'html' ? htmlMessage(html) : textToHtml(body)),
    [format, html, body]
  )
  // Worked out once per change of the message, not as the other fields are typed in
  const bodySize = useMemo(() => jsonSize(htmlBody), [htmlBody])
  // Shown the way the reader shows it, in its sandboxed frame, with its
  // images: it is the sender's own
  // An HTML email with no source yet has nothing to send or preview: its
  // box stays, for the source to be pasted, and Send waits
  const noHtml = format === 'html' && html.trim() === ''
  const framed = useMemo(
    () =>
      format === 'html' && preview && !noHtml ? frameBody(htmlBody, []) : null,
    [format, preview, noHtml, htmlBody]
  )
  const total =
    files.reduce((sum, f) => sum + encodedSize(f), 0) +
    bodySize +
    jsonSize(subject) +
    [to, cc, bcc]
      .flatMap(addresses)
      .reduce((sum, address) => sum + jsonSize(address), 0)
  const tooLarge = total > MAX_ENCODED_BYTES

  const send = async () => {
    setSending(true)
    setError('')
    try {
      const attachments: Attachment[] = await Promise.all(
        files.map(async (file) => ({
          filename: file.name,
          content: new Uint8Array(await file.arrayBuffer()),
        }))
      )
      // From the mailbox the form shows
      await mailbox(backend, from).mail_send({
        client_id: clientId,
        to: addresses(to),
        cc: addresses(cc),
        bcc: addresses(bcc),
        subject,
        html_body: htmlBody,
        attachments,
      })
      onSent(from, clientId)
    } catch (e) {
      setError(errorText(e))
      setSending(false)
      // Minimised while it was sending, it opens to show why it did not go
      setSize((now) => (now === 'minimised' ? 'normal' : now))
    }
  }

  const minimised = size === 'minimised'
  const full = size === 'full'
  return (
    <>
      {full && <div className="backdrop" />}
      <div
        className={`dialog compose ${size}`}
        role="dialog"
        aria-label="New message"
      >
        <div className="compose-bar">
          <h2>{subject.trim() || 'New message'}</h2>
          {/* Minimised, Send and its spinner are out of sight */}
          {minimised && sending && <Spinner />}
          <IconButton
            className="bare"
            label={minimised ? 'Restore' : 'Minimize'}
            icon={minimised ? 'chevronUp' : 'minus'}
            onClick={() => setSize(minimised ? 'normal' : 'minimised')}
          />
          <IconButton
            className="bare full-toggle"
            label={full ? 'Exit full screen' : 'Full screen'}
            icon={full ? 'minimize' : 'maximize'}
            onClick={() => setSize(full ? 'normal' : 'full')}
          />
          <IconButton
            className="bare"
            label="Close"
            icon="close"
            onClick={onClose}
          />
        </div>
        {/* Hidden, not removed, when minimised: the fields keep what they hold */}
        <div className="compose-body" hidden={minimised}>
          {(mailboxes.length > 1 || !listed) && (
            <label>
              From
              <select
                aria-label="From"
                value={from}
                onChange={(e) => setFrom(e.target.value)}
              >
                {mailboxes.map((m) => (
                  <option key={m.local} value={m.local}>
                    {m.address}
                  </option>
                ))}
                {/* A draft from a mailbox no longer listed still says where from */}
                {!listed && <option value={from}>{from}</option>}
              </select>
            </label>
          )}
          <label>
            To
            <input
              aria-label="To"
              value={to}
              onChange={(e) => setTo(e.target.value)}
            />
          </label>
          <label>
            Cc
            <input
              aria-label="Cc"
              value={cc}
              onChange={(e) => setCc(e.target.value)}
            />
          </label>
          <label>
            Bcc
            <input
              aria-label="Bcc"
              value={bcc}
              onChange={(e) => setBcc(e.target.value)}
            />
          </label>
          <label>
            Subject
            <input
              aria-label="Subject"
              value={subject}
              onChange={(e) => setSubject(e.target.value)}
            />
          </label>
          {/* What is sent: the text, or an HTML email, pasted as its source
              or opened from a file */}
          <div className="compose-format">
            <div className="segmented" role="radiogroup" aria-label="Send as">
              {(
                [
                  ['text', 'Text'],
                  ['html', 'HTML email'],
                ] as const
              ).map(([value, label]) => (
                <label key={value}>
                  <input
                    type="radio"
                    name={`format-${clientId}`}
                    checked={format === value}
                    disabled={reading}
                    onChange={() => {
                      setFormat(value)
                      setPickError('')
                    }}
                  />
                  {label}
                </label>
              ))}
            </div>
            {format === 'html' && (
              <>
                <button
                  type="button"
                  className="text-button"
                  aria-pressed={preview && !noHtml}
                  disabled={noHtml}
                  onClick={() => setPreview(!preview)}
                >
                  <Icon name="show" />
                  Preview
                </button>
                <button
                  type="button"
                  className="text-button"
                  onClick={() => htmlPicker.current?.click()}
                >
                  <Icon name="code" />
                  Open an HTML file…
                </button>
              </>
            )}
          </div>
          {format === 'text' ? (
            // Each box its own element, with its own undo and selection
            <textarea
              key="text"
              aria-label="Message"
              value={body}
              readOnly={reading}
              onChange={(e) => {
                setBody(e.target.value)
                setPickError('')
              }}
            />
          ) : framed ? (
            <MessageBody framed={framed} images />
          ) : (
            <textarea
              key="html"
              className="html-source"
              aria-label="HTML source"
              placeholder="Paste the email's HTML here, or open an HTML file."
              spellCheck={false}
              value={html}
              readOnly={reading}
              onChange={(e) => {
                setHtml(e.target.value)
                // A blank source has nothing to preview: typing into it again
                // stays in the box
                if (e.target.value.trim() === '') setPreview(false)
                setPickError('')
              }}
            />
          )}
          <input
            ref={htmlPicker}
            aria-label="HTML file"
            type="file"
            accept=".html,.htm,text/html"
            hidden
            onChange={async (e) => {
              const file = e.target.files?.[0]
              // Cleared, so the same file can be picked again after an edit
              e.target.value = ''
              if (!file) return
              const pick = ++picks.current
              setPickError('')
              // By its size first, so a far larger one is never read or shown
              if (file.size > MAX_ENCODED_BYTES) {
                setReading(false)
                return setPickError(
                  `${file.name} is too large to send: a message can be about 1.9 MB.`
                )
              }
              setReading(true)
              try {
                const bytes = await file.arrayBuffer()
                if (pick !== picks.current) return
                // UTF-8 only, as the message is sent: another encoding would
                // lose its accents, so it is refused rather than guessed
                const text = new TextDecoder('utf-8', { fatal: true }).decode(
                  bytes
                )
                // Shown as its recipients will see it
                setHtml(text)
                setFormat('html')
                setPreview(text.trim() !== '')
              } catch (e) {
                if (pick !== picks.current) return
                setPickError(
                  e instanceof TypeError
                    ? `${file.name} is not UTF-8. Save it as UTF-8 and pick it again.`
                    : `Could not read ${file.name}: ${errorText(e)}`
                )
              } finally {
                if (pick === picks.current) setReading(false)
              }
            }}
          />
          <input
            ref={picker}
            aria-label="Attachments"
            type="file"
            multiple
            hidden
            onChange={(e) => {
              const picked = Array.from(e.target.files ?? [])
              // Cleared, so the same file can be picked again once removed
              e.target.value = ''
              // A file with the name and size of one attached already, or
              // of one earlier in this pick, is taken as a newer copy of it,
              // as after an edit, and replaces it in its place
              setFiles((before) => {
                const next = [...before]
                for (const file of picked) {
                  const at = next.findIndex((f) => fileKey(f) === fileKey(file))
                  if (at >= 0) next[at] = file
                  else next.push(file)
                }
                return next
              })
            }}
          />
          {/* Each pick adds to these, also in a restored draft, whose file
              input cannot be refilled; a cancelled pick adds none */}
          {files.length > 0 && (
            <div className="attached hint" data-testid="attached">
              Attached:{' '}
              <ul aria-label="Attached files">
                {files.map((file) => (
                  <li key={fileKey(file)}>
                    {file.name} ({Math.ceil(file.size / 1024)} KB)
                    <IconButton
                      variant="bare"
                      label="Remove"
                      name={file.name}
                      icon="close"
                      onClick={() =>
                        setFiles((before) => before.filter((f) => f !== file))
                      }
                    />
                  </li>
                ))}
              </ul>
            </div>
          )}
          {tooLarge && (
            <p className="error" role="alert">
              This message is too large to send. It can be about 1.9 MB in all,
              and attachments count a third more than their size.
            </p>
          )}
          {pickError && (
            <p className="error" role="alert">
              {pickError}
            </p>
          )}
          {error && (
            <p className="error" role="alert">
              {error}
            </p>
          )}
          <div className="row">
            <IconButton
              variant="primary"
              label={sending ? 'Sending…' : 'Send'}
              icon="send"
              onClick={send}
              disabled={sending || tooLarge || reading || noHtml}
            />
            <IconButton
              label="Attach"
              icon="paperclip"
              onClick={() => picker.current?.click()}
            />
          </div>
        </div>
      </div>
    </>
  )
}
