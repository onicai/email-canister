// Only in `npm run dev:mock` (vite.mock.config.ts): a fake backend and
// sign-in, so the webmail shows mailboxes and mail without a replica. A call
// it does not answer returns null.

import { AnonymousIdentity } from '@icp-sdk/core/agent'
import { Principal } from '@icp-sdk/core/principal'

import type {
  Backend,
  Entry,
  MeetingRooms,
  MailboxInfo,
  Names,
  OutboxSummary,
  Person,
  StoredBackground,
  Summary,
} from '../src/api'
import type { Session } from '../src/auth'
import { encodeLook, type Look } from '../src/look'

const now = BigInt(Date.now()) * 1_000_000n
const day = 86_400n * 1_000_000_000n

const messages: [string, string, string, string, boolean][] = [
  [
    'Ada Lovelace',
    'ada@example.org',
    'Notes on the analytical engine',
    'I have been thinking about the engine again',
    false,
  ],
  [
    'Grace Hopper',
    'grace@example.org',
    'Compiler meeting moved to Thursday',
    'The room was taken, so we meet on Thursday',
    false,
  ],
  [
    'Alan Turing',
    'alan@example.org',
    'Re: the paper draft',
    'Thanks for the comments, I changed section 3',
    true,
  ],
  [
    'Edsger Dijkstra',
    'ewd@example.org',
    'On the cruelty of teaching',
    'A short note on what we discussed',
    true,
  ],
  [
    'Barbara Liskov',
    'barbara@example.org',
    'Substitution, once more',
    'A subtype should be usable wherever',
    false,
  ],
  [
    'Donald Knuth',
    'dek@example.org',
    'Cheque for a typo',
    'You found an error on page 42, so',
    true,
  ],
  [
    'Margaret Hamilton',
    'mh@example.org',
    'Priority displays',
    'The alarms during the landing were',
    true,
  ],
]

const items: Summary[] = messages.map(
  ([name, address, subject, preview, seen], i) => ({
    uid: BigInt(100 - i),
    state: 1n,
    flags: seen ? 1n : 0n,
    modseq: 1n,
    received_ns: now - (BigInt(i) * day) / 3n,
    sent_at: 0n,
    envelope_from: address,
    subject,
    sender: `${name} <${address}>`,
    attachments: 0n,
    preview,
    raw_bytes: 1000n,
    folder: 0n,
    sender_address: address,
    expires_ns: [],
    kept: false,
  })
)

// How full the mailboxes are, with ?full=<percent>
const query = new URLSearchParams(window.location.search)
const full = /^\d+$/.exec(query.get('full') ?? '')?.[0]
const QUOTA = 2n * 1024n ** 3n

const box = (local: string, members: bigint): MailboxInfo => ({
  local,
  address: `${local}@example.com`,
  members,
  message_count: BigInt(items.length),
  // In the Inbox, as they are now
  unseen: BigInt(
    items.filter((m) => m.folder === 0n && (m.flags & 1n) === 0n).length
  ),
  used_bytes: full ? (QUOTA * BigInt(full) + 99n) / 100n : 12_400_000n,
  quota_bytes: QUOTA,
  uidvalidity: 1n,
})

// The messages start in the Inbox (folder 0), and move between folders,
// for a swipe and its Undo: in all three mailboxes at once, which share them
const page = async (_local: string, request: { folder: bigint }) => ({
  items: items.filter((item) => item.folder === request.folder),
  cursor: [] as [],
})
const these = (uids: bigint[]) => items.filter((m) => uids.includes(m.uid))

// The background chosen since the page loaded: the default at first
let background: StoredBackground = { kind: 0n, mime: '', data: [] }
// The theme chosen since the page loaded: the system's at first
let theme = 0n
// The swipe actions chosen since the page loaded: Trash and Spam at first
let swipes = { left: 0n, right: 1n }
// The meeting rooms set up since the page loaded, one of everyone's at first,
// shared by the three mailboxes, no preset chosen, and the member's OpenChat
// user id
let rooms: MeetingRooms = {
  openchat: '',
  deployment: [
    {
      id: 1n,
      name: 'Team channel',
      link: 'https://oc.app/community/dgegb-daaaa-aaaar-arlhq-cai/channel/1',
    },
  ],
  mailbox: [],
  preset: { kind: 0n, room: 0n },
}
let nextRoom = 2n

// The Admin page: people, two of one name and one without, and mailboxes with
// their members, by their place in the list. What is changed there stays
// until the page reloads, but the domain and the bridge.
const me = new AnonymousIdentity().getPrincipal()
const person = (n: number, name: string, role = false): Person => ({
  principal: Principal.fromUint8Array(
    Uint8Array.from({ length: 29 }, (_, i) => (i * 37 + n * 91) % 256)
  ),
  name: name ? [name] : [],
  is_controller: false,
  admin_role: role,
})
let people: Person[] = [
  { ...person(0, 'Alex Example'), principal: me, is_controller: true },
  person(1, 'Ada Lovelace', true),
  person(2, 'Grace Hopper'),
  person(3, 'Alan Turing'),
  person(4, 'Barbara Liskov'),
  person(5, 'Alan Turing'),
  person(6, ''),
]
const entry = (local: string, members: number[], messages: bigint): Entry => ({
  local,
  members: members.map((n) => ({
    principal: people[n].principal,
    name: [], // withNames fills it in
  })),
  vacant: false,
  disabled: false,
  quota_bytes: QUOTA,
  used_bytes: messages * 61_000n,
  message_count: messages,
  needs_repair: [],
  uidvalidity: 1n,
})
let entries: Entry[] = [
  entry('ada', [1], 412n),
  entry('alex', [0], 97n),
  { ...entry('archive', [], 2310n), disabled: true },
  entry('dmarc-reports', [0, 3], 58n),
  entry('team', [0, 1, 2, 4], 1204n),
  entry('visitors', [5, 6], 12n),
]
const is = (a: Principal) => (b: { principal: Principal }) =>
  b.principal.toText() === a.toText()
const changePerson = (who: Principal, change: Partial<Person>) => {
  if (!people.some(is(who)))
    people = [...people, { ...person(0, ''), principal: who }]
  people = people.map((p) => (is(who)(p) ? { ...p, ...change } : p))
}
const changeEntry = (local: string, change: (e: Entry) => Partial<Entry>) => {
  entries = entries.map((e) => (e.local === local ? { ...e, ...change(e) } : e))
}
const withNames = (e: Entry): Entry => ({
  ...e,
  members: e.members.map((m) => ({
    ...m,
    name: people.find(is(m.principal))?.name ?? [],
  })),
})

const asked = query.get('newer')
const admin = asked !== 'user' && !full

const gateway = ['10 mx1.gateway.example', '10 mx2.gateway.example']
const names: Names = {
  names: [
    { name: 'example.com', canister: [me], state: 'ready', problem: '' },
    {
      name: 'mail.example.com',
      canister: [me],
      state: 'records',
      problem:
        'missing DNS CNAME record from _acme-challenge.mail.example.com. to _acme-challenge.mail.example.com.icp2.io.',
    },
  ],
  mx_wanted: [gateway],
  mx_found: [['10 mx.old.example']],
  mx_ready: false,
  ready: false,
  problem: '',
  checked_ns: [1n],
  sending: [
    {
      ready: false,
      state: 'records',
      problem: '',
      records: [
        {
          name: 'key1._domainkey.example.com',
          kind: 'CNAME',
          value: 'key1.sending.example',
          needed: true,
          found: false,
        },
        {
          name: '_dmarc.example.com',
          kind: 'TXT',
          value: 'v=DMARC1; p=none',
          needed: false,
          found: false,
        },
      ],
    },
  ],
}

const sent = (
  id: bigint,
  subject: string,
  more: Partial<OutboxSummary>
): OutboxSummary => ({
  id,
  state: 2n,
  attempts: 1n,
  created_ns: now - day,
  to: ['ada@example.org', 'grace@example.org'],
  cc: [],
  bcc: [],
  subject,
  attachments: 0n,
  bytes: 1000n,
  last_error: '',
  sent_by: me,
  sent_by_name: [],
  expires_ns: [],
  kept: false,
  retry_ns: [],
  failures: [[]],
  ...more,
})
const outbox = [
  sent(2n, 'It has to wait', {
    state: 0n,
    last_error: 'The DNS records for sending are not there yet.',
    retry_ns: [now + day / 24n],
  }),
  sent(1n, 'One address is wrong', {
    failures: [
      [
        {
          address: 'ada@example.org',
          kind: 'bounced',
          reason: 'no such mailbox',
          at_ns: now,
        },
        {
          address: 'grace@example.org',
          kind: 'complained',
          reason: '',
          at_ns: now,
        },
      ],
    ],
  }),
]

const plainLook: Look = {
  name: 'example.com',
  label: 'Mail',
  tagline: '',
  dark: true,
  roles: [],
  families: [],
  fonts: [],
  logo: [],
  background: [],
  icons: [],
  apple_touch: [],
  files: [],
}

const answers: Partial<Backend> = {
  // As the backend: whoever has a name, a role or a mailbox, and the caller
  admin_people: async () =>
    people.filter(
      (p) =>
        p.name.length > 0 ||
        p.admin_role ||
        p.is_controller ||
        entries.some((e) => e.members.some(is(p.principal)))
    ),
  admin_add_admin: async (who) => changePerson(who, { admin_role: true }),
  admin_remove_admin: async (who) => changePerson(who, { admin_role: false }),
  admin_set_name: async (who, name) =>
    changePerson(who, { name: name ? [name] : [] }),
  admin_list_entries: async () => entries.map(withNames),
  admin_create_mailbox: async ({
    local,
    quota_bytes: quota,
    first_member: first,
  }) => {
    if (entries.some((e) => e.local === local && !e.vacant))
      throw new Error(`${local} already exists.`)
    first.forEach((principal) => changePerson(principal, {}))
    const created = entry(local, [], 0n)
    entries = [
      ...entries.filter((e) => e.local !== local),
      {
        ...created,
        quota_bytes: quota[0] ?? created.quota_bytes,
        members: first.map((principal) => ({ principal, name: [] })),
      },
    ]
  },
  admin_add_member: async (local, principal) => {
    changePerson(principal, {})
    changeEntry(local, (e) => ({
      members: [...e.members, { principal, name: [] }],
    }))
  },
  admin_remove_member: async (local, principal) =>
    changeEntry(local, (e) => ({
      members: e.members.filter((m) => !is(principal)(m)),
    })),
  admin_set_disabled: async (local, disabled) =>
    changeEntry(local, () => ({ disabled })),
  admin_set_quota: async (local, quota) =>
    changeEntry(local, () => ({ quota_bytes: quota })),
  admin_purge: async (local) => {
    changeEntry(local, () => ({
      vacant: true,
      members: [],
      message_count: 0n,
      used_bytes: 0n,
    }))
    return { remaining: 0n }
  },
  admin_retry_moves: async () => 0n,
  admin_check: async () => ({ result: 'ok', instructions: 0n }),
  admin_settings: async () => ({ domain: 'example.com', bridge: [] }),
  // A deployment whose names are not all set up yet, with ?names
  admin_names: async () => (query.has('names') ? [names] : []),
  admin_names_check: async () => names,
  // A look to change, with ?look. A change is not kept.
  admin_look: async () => (query.has('look') ? [encodeLook(plainLook)] : []),
  admin_set_look: async () => {},
  admin_storage_totals: async () => ({
    mailboxes: BigInt(entries.length),
    messages: entries.reduce((sum, e) => sum + e.message_count, 0n),
    used_bytes: entries.reduce((sum, e) => sum + e.used_bytes, 0n),
    database_bytes: 301_000_000n,
    stable_memory_bytes: 1_073_741_824n,
  }),
  admin_ingest_stats: async () => ({
    queued: 0n,
    indexed: entries.reduce((sum, e) => sum + e.message_count, 0n),
    quarantined: 0n,
    quarantined_moves: 0n,
  }),
  admin_meeting_rooms: async () => rooms.deployment,
  admin_meeting_room_put: async (room) => {
    const id = room.id === 0n ? nextRoom++ : room.id
    const others = rooms.deployment.filter((r) => r.id !== id)
    rooms = { ...rooms, deployment: [...others, { ...room, id }] }
    return id
  },
  admin_meeting_room_delete: async (id) => {
    rooms = {
      ...rooms,
      deployment: rooms.deployment.filter((r) => r.id !== id),
    }
  },
  mail_me: async () => ({
    principal: me,
    name: [],
    is_controller: admin,
    is_admin: admin,
    mailboxes: [box('alex', 1n), box('team', 3n), box('dmarc-reports', 2n)],
    backend_version: [__WEBMAIL_VERSION__],
    // The notice of a newer release, which only a page address with ?newer
    // shows, and ?newer=user as someone who is no admin sees it
    latest_release: asked === null ? [] : ['99.0.0'],
  }),
  // A message opens as plain text: its preview as the body
  mail_get: async (local, uid) => {
    const summary = items.find((item) => item.uid === uid) ?? items[0]
    const raw = [
      `From: ${summary.sender}`,
      `To: ${local}@example.com`,
      `Subject: ${summary.subject}`,
      `Date: ${new Date(Number(summary.received_ns / 1_000_000n)).toUTCString()}`,
      'Content-Type: text/plain; charset=utf-8',
      '',
      `${summary.preview}.`,
      '',
    ].join('\r\n')
    return { summary, raw: new TextEncoder().encode(raw), seen_by: [] }
  },
  mail_list: page,
  mail_search: page,
  mail_outbox_list: async () => ({ items: outbox, cursor: [] }),
  mail_outbox_get: async (_local, id) => ({
    summary: outbox.find((m) => m.id === id)!,
    html_body: '<p>Hello</p>',
    attachments: [],
  }),
  mail_retention: async () => ({
    inbox_days: 0n,
    sent_days: 0n,
    spam_days: 30n,
    trash_days: 30n,
  }),
  // Every time below the present one takes some mail
  mail_retention_preview: async (_local, asked) => ({
    inbox: asked.inbox_days > 0n ? 1240n : 0n,
    sent: asked.sent_days > 0n ? 1n : 0n,
    spam: asked.spam_days > 0n && asked.spam_days < 30n ? 12n : 0n,
    trash: asked.trash_days > 0n && asked.trash_days < 30n ? 3n : 0n,
  }),
  mail_blocked: async () => [],
  // As the canister: mail kept for ever is kept no more once it leaves the
  // Inbox
  mail_move: async (_local, uids, folder) => {
    const moved = these(uids)
    const ended = moved.filter((m) => m.kept && folder !== 0n)
    moved.forEach((m) => (m.folder = folder))
    ended.forEach((m) => (m.kept = false))
    const uidsOf = (list: Summary[]) =>
      BigUint64Array.from(list.map((m) => m.uid))
    return [
      BigInt(moved.length),
      uidsOf(moved),
      new BigUint64Array(),
      uidsOf(ended),
    ]
  },
  mail_set_flags: async (_local, uids, set, clear) => {
    these(uids).forEach((m) => (m.flags = (m.flags | set) & ~clear))
  },
  mail_keep: async (_local, uids, kept) => {
    // Only Inbox mail, as the canister
    const changed = these(uids).filter((m) => m.folder === 0n)
    changed.forEach((m) => (m.kept = kept))
    return BigUint64Array.from(changed.map((m) => m.uid))
  },
  mail_block: async () => true,
  mail_unblock: async () => true,
  mail_cal_list: async () => ({ items: [], cursor: [] }),
  mail_background: async () => background,
  mail_background_set: async (chosen) => {
    background = chosen
  },
  mail_theme: async () => theme,
  mail_swipes: async () => swipes,
  mail_swipes_set: async (chosen) => {
    swipes = chosen
  },
  mail_theme_set: async (chosen) => {
    theme = chosen
  },
  mail_meeting_rooms: async () => rooms,
  mail_meeting_room_put: async (_local, room) => {
    const id = room.id === 0n ? nextRoom++ : room.id
    const others = rooms.mailbox.filter((r) => r.id !== id)
    rooms = { ...rooms, mailbox: [...others, { ...room, id }] }
    return id
  },
  mail_meeting_room_delete: async (_local, id) => {
    // As the backend: a preset that named it starts with no meeting
    const named = rooms.preset.kind === 3n && rooms.preset.room === id
    rooms = {
      ...rooms,
      mailbox: rooms.mailbox.filter((r) => r.id !== id),
      preset: named ? { kind: 1n, room: 0n } : rooms.preset,
    }
  },
  mail_meeting_preset_set: async (_local, preset) => {
    rooms = { ...rooms, preset }
  },
  mail_openchat_set: async (openchat) => {
    rooms = { ...rooms, openchat }
  },
}

export function createBackend(): Backend {
  return new Proxy({} as Backend, {
    // Only the backend's methods: not `then`, so it is never taken for a promise
    get: (_, name) =>
      typeof name === 'string' && /^(mail|admin)_/.test(name)
        ? (Reflect.get(answers, name) ?? (async (): Promise<null> => null))
        : undefined,
  })
}

export async function createSession(): Promise<Session> {
  const identity = new AnonymousIdentity()
  return {
    current: async () => identity,
    signIn: async () => identity,
    signOut: async () => {},
    watch: () => () => {},
  }
}
