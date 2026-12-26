// Whether the domain and the webmail's addresses work, and which DNS records
// are missing: what the mail server found when it checked them. Only a
// deployment that was told its other canisters checks them, so others show
// nothing here.

import { useCallback, useEffect, useRef, useState } from 'react'

import {
  errorText,
  type Backend,
  type Names,
  type NameState,
  type SendingState,
} from './api'
import { Spinner } from './Busy'
import { CopyButton, IconButton } from './Buttons'
import { deployment } from './settings'

type DnsRecord = { name: string; type: string; value: string }

// Where a name's records point, as the IC's custom-domain service wants them
const EDGE = 'icp1.io'
const CHALLENGE = 'icp2.io'

// A name that is a domain itself cannot be a CNAME
const isBare = (name: string, domain: string) =>
  name === domain || name.split('.').length === 2

function recordsOf({ name, canister }: NameState, domain: string): DnsRecord[] {
  const [id] = canister
  if (!id) return []
  const bare = isBare(name, domain)
  return [
    {
      name,
      type: bare ? 'ALIAS or ANAME' : 'CNAME',
      value: bare ? EDGE : `${name}.${EDGE}`,
    },
    { name: `_canister-id.${name}`, type: 'TXT', value: id.toText() },
    {
      name: `_acme-challenge.${name}`,
      type: 'CNAME',
      value: `_acme-challenge.${name}.${CHALLENGE}`,
    },
  ]
}

const STATES: Record<string, string> = {
  ready: 'Works',
  registering: 'Almost there: this takes some minutes',
  failed: 'Not registered yet: it is asked for again every hour',
  records: 'DNS records are missing or wrong',
  website: 'The website does not lead to this mail server',
}
const stateOf = (state: string) =>
  STATES[state] ?? 'No answer yet: it is asked again'

function Records({ records }: { records: DnsRecord[] }) {
  return (
    <table>
      <thead>
        <tr>
          <th>Name</th>
          <th>Type</th>
          <th>Value</th>
        </tr>
      </thead>
      <tbody>
        {records.map(({ name, type, value }) => (
          <tr key={`${name} ${value}`}>
            <td data-label="Name">
              <code>{name}</code>
            </td>
            <td data-label="Type">{type}</td>
            <td data-label="Value">
              <span className="row tight">
                <code>{value}</code>
                <CopyButton text={value} name={value} />
              </span>
            </td>
          </tr>
        ))}
      </tbody>
    </table>
  )
}

// Without its priority, which is the domain's own choice
const hostOf = (record: string) => record.split(' ').pop()
const without = (some: string[], others: string[]) =>
  some.filter((one) => !others.some((other) => hostOf(other) === hostOf(one)))

// The gateway's hosts, for the mail to arrive
function MailRecords({ found, domain }: { found: Names; domain: string }) {
  const [wanted] = found.mx_wanted
  const [now] = found.mx_found
  if (found.mx_ready) return <p className="status">Mail: Works</p>
  if (!wanted)
    return <p className="status">Mail: The needed records are not known yet</p>
  const extra = without(now ?? [], wanted)
  const missing = without(wanted, now ?? [])
  return (
    <>
      <p className="status">
        Mail: {now ? 'MX records are missing or wrong' : stateOf('unknown')}
      </p>
      <p className="hint">
        Change these last, once {domain} works above. From then on, mail for{' '}
        {domain} arrives here, and no longer at the mail service that the domain
        has today. Each value is a priority and a host: some providers have a
        field for each.
      </p>
      {missing.length > 0 && (
        <Records
          records={missing.map((value) => ({
            name: domain,
            type: 'MX',
            value,
          }))}
        />
      )}
      {extra.length > 0 && (
        <p className="warning">
          Remove these MX records too, or mail keeps going there:{' '}
          {extra.join(', ')}
        </p>
      )}
    </>
  )
}

const SENDING_STATES: Record<string, string> = {
  ready: 'Works',
  preparing: 'Almost there: this takes some minutes',
  records: 'DNS records are missing or wrong',
  website: 'The website does not lead to this mail server',
  paused: 'Paused: mail waits until it can be sent',
  refused: 'Mail of this domain cannot be sent',
}

// The records for the mail that leaves, when the canister that sends it says
// which it needs
function SendingRecords({ sending }: { sending: SendingState }) {
  const missing = (needed: boolean) =>
    sending.records
      .filter((r) => r.needed === needed && !r.found)
      .map(({ name, kind, value }) => ({ name, type: kind, value }))
  const needed = missing(true)
  const advised = missing(false)
  return (
    <div data-testid="sending-records">
      <p className="status">
        Sending: {SENDING_STATES[sending.state] ?? stateOf(sending.state)}
      </p>
      {sending.problem && <p className="hint">{sending.problem}</p>}
      {needed.length > 0 && <Records records={needed} />}
      {advised.length > 0 && (
        <>
          <p className="hint">
            These records are advised too: with them, other mail services trust
            your mail more.
          </p>
          <Records records={advised} />
        </>
      )}
    </div>
  )
}

// While another check runs, such as the mail server's own
const AGAIN_MS = 5_000
const TRIES = 24

export function DomainNames({
  backend,
  domain,
}: {
  backend: Backend
  domain: string
}) {
  const [found, setFound] = useState<Names | null>(null)
  const [checking, setChecking] = useState(false)
  const [error, setError] = useState('')
  const shown = useRef(false)

  const check = useCallback(async () => {
    setChecking(true)
    setError('')
    for (let tried = 1; shown.current; tried++) {
      try {
        const names = await backend.admin_names_check()
        if (shown.current) setFound(names)
        break
      } catch (e) {
        if (tried === TRIES || !errorText(e).startsWith('checking:')) {
          setError(errorText(e))
          break
        }
        await new Promise((resolve) => setTimeout(resolve, AGAIN_MS))
      }
    }
    setChecking(false)
  }, [backend])

  useEffect(() => {
    shown.current = true
    backend.admin_names().then(
      ([names]) => {
        if (!shown.current || !names) return
        setFound(names)
        if (names.checked_ns.length === 0) check()
      },
      () => {} // the page's other calls say so
    )
    return () => {
      shown.current = false
    }
  }, [backend, check])

  if (!found) return null
  const [checked] = found.checked_ns
  return (
    <section aria-label="Domain" data-testid="domain-names">
      <h3>Domain</h3>
      <div className="row">
        <p className="hint" role="status">
          {found.ready
            ? 'Every address works, and mail arrives here.'
            : 'Add the records below where the domain’s DNS is managed, usually the company that you bought it from. This page then shows what is still missing. New records can take an hour to be seen.'}
        </p>
        {checking ? (
          <Spinner />
        ) : (
          <IconButton label="Check again" icon="refresh" onClick={check} />
        )}
      </div>
      {error && (
        <p className="error" role="alert">
          {error}
        </p>
      )}
      {found.problem && <p className="error">{found.problem}</p>}
      {checked !== undefined && (
        <>
          {found.names.map((each) => (
            <div key={each.name} data-testid={`name-${each.name}`}>
              <p className="status">
                {each.name}: {stateOf(each.state)}
              </p>
              {each.problem && <p className="hint">{each.problem}</p>}
              {each.state === 'website' && (
                <p className="hint">
                  The website must answer at{' '}
                  <code>
                    https://{each.name}/.well-known/ic-smtp-canister-id
                  </code>{' '}
                  with <code>{deployment().backend}</code>
                </p>
              )}
              {(each.state === 'records' || each.state === 'unknown') && (
                <Records records={recordsOf(each, domain)} />
              )}
            </div>
          ))}
          <MailRecords found={found} domain={domain} />
          {found.sending.map((sending) => (
            <SendingRecords key="sending" sending={sending} />
          ))}
        </>
      )}
    </section>
  )
}
