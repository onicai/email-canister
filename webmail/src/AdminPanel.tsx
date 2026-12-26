// Admins only, enforced by the backend: hiding this is just tidiness. It
// shows counts and sizes, and the backend has no call that returns mail here.

import { useCallback, useEffect, useMemo, useRef, useState } from 'react'
import { Principal } from '@icp-sdk/core/principal'

import {
  errorText,
  type Backend,
  type Entry,
  type IngestStats,
  type MeetingRoom,
  type Member,
  type Person as StoredPerson,
  type Settings,
  type StorageTotals,
} from './api'
import { BusyNote, ChangeForm, showOnPage } from './Busy'
import { IconButton } from './Buttons'
import { DomainNames } from './DomainNames'
import { LookEditor } from './LookEditor'
import { formatBytes as size, memberName, shortId } from './format'
import { RoomEditor } from './MeetingRooms'
import {
  MemberDialog,
  NOBODY,
  pickedId,
  PersonPicker,
  UserIdInput,
  type Named,
} from './PersonPicker'

const GIB = 1024 ** 3

// A quota typed in GB, in bytes; null unless it is a decimal number of at
// least 1 MB
function quotaBytes(text: string): bigint | null {
  if (!/^(\d+(\.\d*)?|\.\d+)$/.test(text)) return null
  const megabytes = Math.round(Number(text) * 1024)
  return Number.isFinite(megabytes) && megabytes >= 1
    ? BigInt(megabytes) * 1024n * 1024n
    : null
}

// A User ID as typed or pasted; what is wrong with it helps nobody fix it
function userId(text: string): Principal {
  try {
    return Principal.fromText(text.trim())
  } catch {
    throw new Error(
      'That is not a whole User ID. Copy it again from where it was sent.'
    )
  }
}

// Someone as an action names them: the name alone could be anyone's
const identified = (principal: string, name = '') =>
  name ? `${name} (${principal})` : principal
const identifiedMember = (member: Member) =>
  identified(member.principal.toText(), member.name[0])

// Everyone the canister knows by a name, a membership or the admin role, with
// the mailboxes they are in
interface Person extends Named {
  mailboxes: string[]
  controller: boolean // an admin without the role, which is not given here
  admin: boolean // has the admin role
}

function peopleOf(stored: StoredPerson[], entries: Entry[]): Person[] {
  const mailboxes = new Map<string, string[]>()
  for (const entry of entries) {
    for (const member of entry.members) {
      const principal = member.principal.toText()
      const theirs = mailboxes.get(principal)
      if (theirs) theirs.push(entry.local)
      else mailboxes.set(principal, [entry.local])
    }
  }
  const named = new Map<string, number>()
  for (const { name } of stored)
    if (name[0]) named.set(name[0], (named.get(name[0]) ?? 0) + 1)
  const people = stored.map((person) => {
    const principal = person.principal.toText()
    const name = person.name[0] ?? ''
    return {
      principal,
      name,
      label:
        (named.get(name) ?? 0) > 1 ? `${name} (${shortId(principal)})` : name,
      mailboxes: mailboxes.get(principal) ?? [],
      controller: person.is_controller,
      admin: person.admin_role,
    }
  })
  return people.sort(
    (a, b) =>
      (a.name || '\uffff').localeCompare(b.name || '\uffff') ||
      a.principal.localeCompare(b.principal)
  )
}

function status(entry: Entry): string {
  if (entry.vacant) return 'Free'
  if (entry.needs_repair.length > 0) return 'Needs repair'
  return entry.disabled ? 'Disabled' : 'Active'
}

const roleOf = (person: Person) =>
  [person.controller && 'Controller', person.admin && 'Admin']
    .filter(Boolean)
    .join(', ') || '—'

export function AdminPanel({
  backend,
  me,
  welcome,
  onChanged,
}: {
  backend: Backend
  me: string // who is signed in
  welcome: boolean // they became the first admin just now
  onChanged: () => void // after any action, which may change what they may see
}) {
  const [entries, setEntries] = useState<Entry[]>([])
  const [stored, setStored] = useState<StoredPerson[]>([])
  const [totals, setTotals] = useState<StorageTotals | null>(null)
  const [stats, setStats] = useState<IngestStats | null>(null)
  const [settings, setSettings] = useState<Settings | null>(null)
  const [first, setFirst] = useState(NOBODY)
  // The mailbox a member is being added to, as listed when that began, and
  // the button that began it
  const [adding, setAdding] = useState<{
    entry: Entry
    button: HTMLElement
  } | null>(null)
  // The person being added to People
  const [newId, setNewId] = useState('')
  const [newName, setNewName] = useState('')
  const [local, setLocal] = useState('')
  const [newQuota, setNewQuota] = useState('')
  // Names being typed, by principal, kept across reloads until saved
  const [names, setNames] = useState<Record<string, string>>({})
  // Names saved since the last load, which then shows what the canister holds
  const savedNames = useRef(new Map<string, string>())
  const [domain, setDomain] = useState('')
  const [bridge, setBridge] = useState('')
  const [busy, setBusy] = useState('')
  const [notice, setNotice] = useState('')
  // A load's error, and an action's: a load that ends clears only its own,
  // so an action that failed meanwhile keeps its message
  const [loadError, setLoadError] = useState('')
  const [error, setError] = useState('')

  // The deployment's meeting rooms, null until they load
  const [rooms, setRooms] = useState<MeetingRoom[] | null>(null)
  const [roomsError, setRoomsError] = useState('')
  const latestRooms = useRef(0)
  const loadRooms = useCallback(async () => {
    const request = ++latestRooms.current
    try {
      const found = await backend.admin_meeting_rooms()
      if (request !== latestRooms.current) return
      setRooms(found)
      setRoomsError('')
    } catch (e) {
      if (request === latestRooms.current) setRoomsError(errorText(e))
    }
  }, [backend])
  useEffect(() => {
    loadRooms()
  }, [loadRooms])

  // Replies can arrive out of order, and only the newest may be shown
  const latestLoad = useRef(0)
  const refocus = useRef<HTMLElement | null>(null)
  // The settings as last loaded into the Domain and Bridge fields
  const shown = useRef({ domain: '', bridge: '' })

  const load = useCallback(async () => {
    const request = ++latestLoad.current
    try {
      const [e, p, t, s, c] = await Promise.all([
        backend.admin_list_entries(),
        backend.admin_people(),
        backend.admin_storage_totals(),
        backend.admin_ingest_stats(),
        backend.admin_settings(),
      ])
      if (request !== latestLoad.current) return
      setEntries(e)
      setStored(p)
      // A name typed in People stays until it is saved, or the list shows
      // it stored
      const held = new Map(
        p.map((person) => [person.principal.toText(), person.name[0] ?? ''])
      )
      const saved = savedNames.current
      savedNames.current = new Map()
      setNames((typed) =>
        Object.fromEntries(
          Object.entries(typed).filter(
            ([principal, name]) =>
              held.has(principal) &&
              held.get(principal) !== name.trim() &&
              saved.get(principal) !== name
          )
        )
      )
      setTotals(t)
      setStats(s)
      // A field the admin has edited since the last load keeps the edit
      const before = shown.current
      const bridgeText = c.bridge[0]?.toText() ?? ''
      setDomain((d) => (d === before.domain ? c.domain : d))
      setBridge((b) => (b === before.bridge ? bridgeText : b))
      shown.current = { domain: c.domain, bridge: bridgeText }
      setSettings(c)
      setLoadError('')
    } catch (e) {
      if (request === latestLoad.current) setLoadError(errorText(e))
    }
  }, [backend])

  // The control that started an action has the focus again once it ends
  useEffect(() => {
    if (busy !== '') return
    refocus.current?.focus()
    refocus.current = null
  }, [busy])

  useEffect(() => {
    load()
  }, [load])

  const run = async (
    label: string,
    action: () => Promise<unknown>,
    from: Element | null = document.activeElement
  ) => {
    // The controls are disabled meanwhile, which takes the focus away
    refocus.current = from instanceof HTMLElement ? from : null
    setBusy(label)
    setNotice('')
    setError('')
    try {
      await action()
    } catch (e) {
      setError(errorText(e))
    } finally {
      setBusy('')
      // Also after a refusal: the action may have changed something first.
      // The controls do not wait for it, so a reload that hangs holds nothing.
      onChanged()
      load()
    }
  }

  const people = useMemo(() => peopleOf(stored, entries), [stored, entries])

  // Who can no longer be chosen is not picked again if their name comes back
  useEffect(() => {
    if (first.id !== '' && pickedId(first, people) === '')
      setFirst((now) => (now.other ? now : NOBODY))
  }, [first, people])

  const addressOf = (local: string) => {
    const saved = settings?.domain
    return saved ? `${local}@${saved}` : local
  }

  // Creates a new mailbox, with its first member if one is given, in one call
  // that the canister refuses whole for an address in use. It never adds
  // anyone to an existing mailbox: that gives them all its mail, so it is a
  // separate, confirmed action on the mailbox's row.
  const create = () => {
    const quotaText = newQuota.trim()
    const bytes = quotaBytes(quotaText)
    if (quotaText !== '' && bytes === null) {
      setError(
        'Enter the quota as a number of GB, at least 0.001, or leave it empty.'
      )
      return
    }
    return run('Creating…', async () => {
      const id = pickedId(first, people)
      await backend.admin_create_mailbox({
        local: local.trim(),
        quota_bytes: bytes === null ? [] : [bytes],
        first_member: id === '' ? [] : [userId(id)],
      })
      setFirst(NOBODY)
      setLocal('')
      setNewQuota('')
    })
  }

  // Gives one more principal access to all of an existing mailbox's mail,
  // once the admin has confirmed it for this mailbox by name. The canister
  // refuses it if the address was created again since this list was read.
  // Returns why the User ID is none, for the dialog, which stays open then
  // and when the admin declines.
  const addMember = (
    entry: Entry,
    id: string,
    button: HTMLElement
  ): string | undefined => {
    let member: Principal
    try {
      member = userId(id)
    } catch (e) {
      return errorText(e)
    }
    const who = identified(member.toText(), nameOf(member.toText()))
    if (
      !window.confirm(
        `Give ${who} access to all mail in ${addressOf(entry.local)}? They can read, delete and send from it.`
      )
    )
      return
    setAdding(null)
    // Its dialog is closed, so the page's bar shows it
    showOnPage(
      run(
        'Adding…',
        () =>
          backend.admin_add_member(entry.local, member, [entry.uidvalidity]),
        button
      )
    )
  }

  const nameOf = (principal: string) =>
    people.find((person) => person.principal === principal)?.name

  // Names someone who is in no mailbox yet, so that they can be chosen by
  // name. It gives them access to nothing.
  const addPerson = () =>
    run('Saving…', async () => {
      const person = userId(newId)
      if (person.isAnonymous())
        throw new Error('That is the User ID of everyone who is not signed in.')
      // A name they have is changed in their own row, not by mistake here.
      // The list shown may be old, or not loaded.
      const stored = await backend.admin_people()
      if (stored.some((p) => p.principal.toText() === person.toText()))
        throw new Error(`${person.toText()} is in People already.`)
      await backend.admin_set_name(person, newName.trim())
      setNewId('')
      setNewName('')
    })

  // The list holds the caller, so this is known once it loads
  const isController = stored.some(
    (p) => p.is_controller && p.principal.toText() === me
  )

  // The admin role is given and taken only here, each time confirmed with
  // the person's name and what it means
  const makeAdmin = (person: Person) => {
    if (
      !window.confirm(
        `Make ${identified(person.principal, person.name)} an admin? They can do everything on this page but change the bridge: create, disable and purge mailboxes, change members, names and settings, and give and take the admin role. They can add anyone, themselves included, to any mailbox, and then read its mail.`
      )
    )
      return
    return run('Saving…', () =>
      backend.admin_add_admin(Principal.fromText(person.principal))
    )
  }

  const removeAdmin = (person: Person) => {
    const who = identified(person.principal, person.name)
    const after = person.controller
      ? 'They stay an admin, as a controller of the canister.'
      : person.principal === me
        ? 'This is you: you can no longer use this page. You stay a member of your mailboxes.'
        : 'They can no longer use this page. They stay a member of their mailboxes.'
    if (!window.confirm(`Take the admin role from ${who}? ${after}`)) return
    return run('Saving…', () =>
      backend.admin_remove_admin(Principal.fromText(person.principal))
    )
  }

  const removeMember = (entry: Entry, member: Member) => {
    if (
      !window.confirm(
        `Remove ${identifiedMember(member)} from ${addressOf(entry.local)}? They lose access to all of its mail at once.`
      )
    )
      return
    return run('Removing…', () =>
      backend.admin_remove_member(entry.local, member.principal)
    )
  }

  // An empty name removes it: members then see the start of the User ID
  const saveName = (person: Person) => {
    const typed = names[person.principal] ?? person.name
    return run('Saving…', async () => {
      await backend.admin_set_name(
        Principal.fromText(person.principal),
        typed.trim()
      )
      savedNames.current.set(person.principal, typed)
    })
  }

  const purge = (entry: Entry) => {
    if (
      !window.confirm(
        `Permanently delete all mail of ${entry.local}? This cannot be undone.`
      )
    )
      return
    return run(`Purging ${entry.local}…`, async () => {
      let remaining = 1n
      while (remaining > 0n) {
        remaining = (await backend.admin_purge(entry.local)).remaining
        setBusy(`Purging ${entry.local}: ${size(remaining)} left…`)
      }
    })
  }

  // Mail that could not be moved into the mailbox waits in the queue, until this
  const retryMoves = (entry: Entry) =>
    run(`Retrying ${entry.local}…`, async () => {
      const count = await backend.admin_retry_moves(entry.local)
      setNotice(
        count === 0n
          ? `${entry.local} has no stuck mail.`
          : `Queued ${count} stuck message${count === 1n ? '' : 's'} for ${entry.local} again.`
      )
    })

  // A check of the whole file holds the mailbox for repair when it finds a
  // problem, and releases it when it finds none
  const check = (entry: Entry) =>
    run(`Checking ${entry.local}…`, async () => {
      const { result } = await backend.admin_check(entry.local, [])
      // A file that cannot be opened now is not held: the check says only that
      setNotice(
        result === 'ok'
          ? `${entry.local}: the mailbox is sound.`
          : result === 'the file cannot be opened'
            ? `${entry.local}: the file cannot be opened now. Check it again later.`
            : `${entry.local} needs repair: ${result}`
      )
    })

  const setQuota = (entry: Entry) => {
    const shown = String(Number(entry.quota_bytes) / GIB)
    const text = window.prompt(`Quota for ${entry.local}, in GB`, shown)
    // Unchanged, it stays as it is: the GB shown can be rounded
    if (!text || text === shown) return
    const bytes = quotaBytes(text.trim())
    if (bytes === null) {
      setError('Enter a number of GB, at least 0.001.')
      return
    }
    return run('Saving…', () => backend.admin_set_quota(entry.local, bytes))
  }

  return (
    <section className="admin" aria-label="Administration">
      <h2>Administration</h2>
      {welcome && (
        <div className="warning" data-testid="welcome">
          <p>
            <strong>You are the administrator of this mail server now.</strong>{' '}
            If you lose this sign-in while you are the only administrator,
            nobody can give you the role back. So add a second passkey to your
            Internet Identity today, or make a second person an administrator
            under <em>People</em>.
          </p>
        </div>
      )}
      {(error || loadError) && (
        <p className="error" role="alert">
          {[error, loadError].filter(Boolean).join(' — ')}
        </p>
      )}
      {busy && (
        <p className="hint" role="status">
          {busy}
        </p>
      )}
      {/* The line above says it; this one speaks for the meeting rooms */}
      {!busy && <BusyNote />}
      {notice && (
        <p className="hint" role="status" data-testid="notice">
          {notice}
        </p>
      )}

      {settings && (
        <DomainNames
          key={`${settings.domain} ${settings.bridge.join()}`}
          backend={backend}
          domain={settings.domain}
        />
      )}

      {totals && stats && (
        <dl className="stats" data-testid="totals">
          <div>
            <dt>Mailboxes</dt>
            <dd>{totals.mailboxes.toString()}</dd>
          </div>
          <div>
            <dt>Messages</dt>
            <dd>{totals.messages.toString()}</dd>
          </div>
          <div>
            <dt>Mail stored</dt>
            <dd>{size(totals.used_bytes)}</dd>
          </div>
          <div>
            <dt>Database</dt>
            <dd>{size(totals.database_bytes)}</dd>
          </div>
          <div>
            <dt>Stable memory reserved</dt>
            <dd>{size(totals.stable_memory_bytes)}</dd>
          </div>
          <div>
            <dt>Being processed</dt>
            <dd>{stats.queued.toString()}</dd>
          </div>
          <div>
            <dt>Quarantined in mailboxes</dt>
            <dd>{stats.quarantined.toString()}</dd>
          </div>
          <div>
            <dt>Quarantined in the queue</dt>
            <dd>{stats.quarantined_moves.toString()}</dd>
          </div>
        </dl>
      )}

      {/* Every control waits while an action runs */}
      <fieldset
        className="controls"
        aria-label="Mailboxes and settings"
        disabled={busy !== ''}
      >
        <details className="help">
          <summary>How people get their mail</summary>
          <p>
            Someone new signs in and sees <em>Not activated yet</em> with their
            User ID, which they send you.
          </p>
          <ul>
            <li>
              <strong>Their own mailbox:</strong> create it with them as its
              first member.
            </li>
            <li>
              <strong>A shared mailbox</strong>, such as one for a team: create
              it, then use <em>Add member</em> on its row for each person. Every
              member can read, delete and send from it, and sees who opened and
              who sent each message.
            </li>
            <li>
              One sign-in shows every mailbox the person is a member of. Under{' '}
              <em>People</em>, give them the name the other members see, and by
              which you can choose them here.
            </li>
            <li>
              <strong>Another admin:</strong> under <em>People</em>, use{' '}
              <em>Make admin</em> on their row. An admin can do everything on
              this page but change the bridge, which takes a controller.
            </li>
          </ul>
        </details>

        <h3>New mailbox</h3>
        <ChangeForm className="row wrap" onSubmit={create}>
          <input
            aria-label="Address"
            placeholder="Address, before the @"
            value={local}
            onChange={(e) => setLocal(e.target.value)}
            required
          />
          <PersonPicker
            people={people}
            label="First member"
            none="First member (optional)"
            picked={first}
            onPick={setFirst}
          />
          <input
            aria-label="Quota in GB"
            placeholder="Quota in GB (optional)"
            inputMode="decimal"
            value={newQuota}
            onChange={(e) => setNewQuota(e.target.value)}
          />
          <IconButton
            variant="primary"
            type="submit"
            label="Create"
            icon="plus"
          />
        </ChangeForm>

        <h3>Mailboxes</h3>
        <table>
          <thead>
            <tr>
              <th>Address</th>
              <th>Members</th>
              <th>Status</th>
              <th>Messages</th>
              <th>Used</th>
              <th>Quota</th>
              <th />
            </tr>
          </thead>
          <tbody>
            {entries.map((entry) => {
              const vacant = entry.vacant
              return (
                <tr key={entry.local} data-testid={`entry-${entry.local}`}>
                  <td>{entry.local}</td>
                  <td data-label="Members">
                    {entry.members.length === 0 ? (
                      '—'
                    ) : (
                      <ul className="members">
                        {entry.members.map((member) => (
                          <li key={member.principal.toText()}>
                            <span title={member.principal.toText()}>
                              {memberName(
                                member.principal.toText(),
                                member.name
                              )}
                            </span>
                            <IconButton
                              label={`Remove ${identifiedMember(member)} from ${entry.local}`}
                              icon="removeMember"
                              onClick={() => removeMember(entry, member)}
                            />
                          </li>
                        ))}
                      </ul>
                    )}
                  </td>
                  <td data-label="Status" title={entry.needs_repair[0]}>
                    {status(entry)}
                  </td>
                  <td data-label="Messages">
                    {entry.message_count.toString()}
                  </td>
                  <td data-label="Used">{size(entry.used_bytes)}</td>
                  <td data-label="Quota">{size(entry.quota_bytes)}</td>
                  <td>
                    <div className="actions">
                      {!vacant && (
                        <IconButton
                          label={entry.disabled ? 'Enable' : 'Disable'}
                          icon={entry.disabled ? 'unblock' : 'block'}
                          onClick={() =>
                            run('Saving…', () =>
                              backend.admin_set_disabled(
                                entry.local,
                                !entry.disabled
                              )
                            )
                          }
                        />
                      )}
                      {!vacant && (
                        <IconButton
                          label="Add member"
                          icon="addMember"
                          onClick={(e) => {
                            setError('')
                            setAdding({ entry, button: e.currentTarget })
                          }}
                        />
                      )}
                      {!vacant && (
                        <IconButton
                          label="Quota"
                          icon="quota"
                          onClick={() => setQuota(entry)}
                        />
                      )}
                      {!vacant && (
                        <IconButton
                          label="Retry stuck mail"
                          icon="refresh"
                          onClick={() => retryMoves(entry)}
                        />
                      )}
                      {!vacant && (
                        <IconButton
                          label="Check"
                          icon="checkMailbox"
                          onClick={() => check(entry)}
                        />
                      )}
                      {entry.disabled && !vacant && (
                        <IconButton
                          variant="danger"
                          label="Purge"
                          icon="trash"
                          onClick={() => purge(entry)}
                        />
                      )}
                    </div>
                  </td>
                </tr>
              )
            })}
          </tbody>
        </table>

        <h3>People</h3>
        <p className="hint">
          Someone in no mailbox yet can be added here, to be chosen by name
          above or made an admin. That alone gives them access to nothing. A
          person with no mailbox and no role leaves this list once their name is
          removed.
        </p>
        <ChangeForm className="row wrap" onSubmit={addPerson}>
          <input
            aria-label="New person’s name"
            placeholder="Name members see"
            value={newName}
            onChange={(e) => setNewName(e.target.value)}
            pattern=".*\S.*"
            required
          />
          <UserIdInput
            label="New person’s ID"
            value={newId}
            onChange={setNewId}
          />
          <IconButton
            variant="primary"
            type="submit"
            label="Add person"
            icon="plus"
          />
        </ChangeForm>
        {people.length > 0 && (
          <table>
            <thead>
              <tr>
                <th>Name</th>
                <th>User ID</th>
                <th>Mailboxes</th>
                <th>Role</th>
              </tr>
            </thead>
            <tbody>
              {people.map((person) => (
                <tr
                  key={person.principal}
                  data-testid={`person-${person.principal}`}
                >
                  <td>
                    <ChangeForm
                      className="row tight"
                      onSubmit={() => saveName(person)}
                    >
                      <input
                        aria-label="Name"
                        placeholder="Name members see"
                        value={names[person.principal] ?? person.name}
                        onChange={(e) =>
                          setNames((n) => ({
                            ...n,
                            [person.principal]: e.target.value,
                          }))
                        }
                      />
                      <IconButton
                        type="submit"
                        label="Save name"
                        icon="check"
                      />
                    </ChangeForm>
                  </td>
                  <td data-label="User ID" className="mono">
                    {person.principal}
                  </td>
                  <td data-label="Mailboxes">
                    {person.mailboxes.join(', ') || '—'}
                  </td>
                  <td data-label="Role">
                    <span className="role">
                      {roleOf(person)}
                      {person.admin ? (
                        <IconButton
                          label="Remove admin role"
                          icon="removeAdmin"
                          onClick={() => removeAdmin(person)}
                        />
                      ) : (
                        !person.controller && (
                          <IconButton
                            label="Make admin"
                            icon="addAdmin"
                            onClick={() => makeAdmin(person)}
                          />
                        )
                      )}
                    </span>
                  </td>
                </tr>
              ))}
            </tbody>
          </table>
        )}

        <LookEditor backend={backend} />

        <h3>Meeting rooms</h3>
        <p className="hint">
          The OpenChat groups and community channels that every member of every
          mailbox can pick as an event’s Video meeting. Members cannot change
          them. Use private ones: a public group or channel allows only
          broadcast calls.
        </p>
        {roomsError && (
          <p className="error" role="alert">
            {roomsError}
          </p>
        )}
        <RoomEditor
          label="Everyone’s meeting rooms"
          rooms={rooms}
          failed={roomsError !== ''}
          put={(room) => backend.admin_meeting_room_put(room)}
          remove={(id) => backend.admin_meeting_room_delete(id)}
          onChanged={loadRooms}
        />

        {settings && (
          <>
            <h3>Settings</h3>
            <ChangeForm
              className="row"
              onSubmit={() =>
                run('Saving…', async () => {
                  await backend.admin_set_domain(domain.trim())
                  // Saved, so the reload shows it as the canister stores it
                  shown.current.domain = domain
                })
              }
            >
              <input
                aria-label="Domain"
                placeholder="Mail domain"
                value={domain}
                onChange={(e) => setDomain(e.target.value)}
              />
              <IconButton type="submit" label="Save domain" icon="check" />
            </ChangeForm>
            {/* Only a controller sets it, as the bridge sees all sent mail */}
            <ChangeForm
              className="row"
              onSubmit={() => {
                if (!isController) return
                return run('Saving…', async () => {
                  await backend.admin_set_bridge(
                    Principal.fromText(bridge.trim())
                  )
                  shown.current.bridge = bridge
                })
              }}
            >
              <input
                aria-label="Bridge"
                placeholder="Sending bridge canister"
                value={bridge}
                readOnly={!isController}
                onChange={(e) => setBridge(e.target.value)}
              />
              {isController && (
                <IconButton type="submit" label="Save bridge" icon="check" />
              )}
            </ChangeForm>
            {!isController && (
              <p className="hint">
                Only a controller of the canister can change the bridge that
                sends the mail.
              </p>
            )}
          </>
        )}
      </fieldset>
      {adding && (
        <MemberDialog
          address={addressOf(adding.entry.local)}
          people={people.filter(
            (person) => !person.mailboxes.includes(adding.entry.local)
          )}
          onAdd={(id) => addMember(adding.entry, id, adding.button)}
          onClose={() => setAdding(null)}
        />
      )}
    </section>
  )
}
