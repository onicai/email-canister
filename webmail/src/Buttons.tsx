// Buttons that look and read the same wherever they appear

import {
  useContext,
  useState,
  type ButtonHTMLAttributes,
  type MouseEvent,
  type Ref,
} from 'react'

import { FormBusy, Spinner, useBusyClick } from './Busy'
import { Icon, type IconName } from './Icon'

// A button that is only its icon: the label is its tooltip, and with `name`,
// which says what it acts on where there are several, its name. A bare one
// keeps the icon's own size, as in a list row. In a form it submits only
// with type="submit": a plain button by default, so that an action such as
// Delete never also saves. While the promise its onClick returns is under
// way, a spinner takes the icon's place and another click does nothing. The
// submit button of a ChangeForm shows the same for the form's change, and
// `busy` for one that began elsewhere, as in a confirmation that closed.
export function IconButton({
  label,
  name,
  icon,
  variant,
  className,
  type = 'button',
  busy,
  onClick,
  ...props
}: {
  label: string
  name?: string
  icon: IconName
  variant?: 'primary' | 'danger' | 'bare'
  busy?: boolean
  onClick?: (e: MouseEvent<HTMLButtonElement>) => unknown
  ref?: Ref<HTMLButtonElement>
} & Omit<
  ButtonHTMLAttributes<HTMLButtonElement>,
  'aria-label' | 'title' | 'children' | 'name' | 'onClick'
>) {
  const submitting = useContext(FormBusy) && type === 'submit'
  const [shown, click] = useBusyClick(onClick, busy || submitting)
  const kind = variant === 'bare' ? ['bare'] : ['icon-button', variant]
  return (
    <button
      {...props}
      type={type}
      className={[...kind, className].filter(Boolean).join(' ')}
      aria-label={name ? `${label}: ${name}` : label}
      title={label}
      aria-busy={shown || undefined}
      onClick={click}
    >
      {shown ? <Spinner /> : <Icon name={icon} />}
    </button>
  )
}

// Copies the text. One that cannot, as without the browser's leave, still
// offers to: the text is there to be selected.
export function CopyButton({
  text,
  label = 'Copy',
  name,
  variant,
}: {
  text: string
  label?: string
  name?: string
  variant?: 'primary'
}) {
  const [copied, setCopied] = useState('')
  const done = copied === text
  return (
    <IconButton
      variant={variant}
      label={done ? 'Copied' : label}
      name={name}
      icon={done ? 'check' : 'copy'}
      onClick={() =>
        navigator.clipboard.writeText(text).then(
          () => setCopied(text),
          () => setCopied('')
        )
      }
    />
  )
}

// Back to the list; shown at phone width only, where a toolbar is short of room
export function BackButton({ onClick }: { onClick: () => void }) {
  return (
    <IconButton className="back" label="Back" icon="back" onClick={onClick} />
  )
}

// What a message's star does: on, or off again
export const starLabel = (flagged: boolean) => (flagged ? 'Unstar' : 'Star')

// A message's star; name says which message, where there are several
export function StarButton({
  flagged,
  name,
  onClick,
}: {
  flagged: boolean
  name?: string
  onClick: () => void
}) {
  const label = starLabel(flagged)
  return (
    <button
      className={flagged ? 'bare star on' : 'bare star'}
      aria-label={name ? `${label} ${name}` : label}
      aria-pressed={flagged}
      title={label}
      onClick={onClick}
    >
      <Icon name="star" />
    </button>
  )
}

export const keepLabel = (kept: boolean) =>
  kept ? 'Stop keeping' : 'Keep for ever'

// A message a member keeps for ever, past its box's window: pressed while it
// is kept
export function KeepButton({
  kept,
  name,
  variant,
  onClick,
}: {
  kept: boolean
  name?: string // which message, where there are several
  variant?: 'bare' // in a list row
  onClick: () => void
}) {
  return (
    <IconButton
      variant={variant}
      name={name}
      className={kept ? 'kept on' : 'kept'}
      label={keepLabel(kept)}
      icon="keep"
      aria-pressed={kept}
      onClick={onClick}
    />
  )
}
