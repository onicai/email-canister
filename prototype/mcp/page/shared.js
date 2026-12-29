// For the page and the tests

export const idl = ({ IDL }) =>
  IDL.Service({
    allow: IDL.Func([IDL.Text, IDL.Text, IDL.Text, IDL.Text, IDL.Text], [IDL.Text], []),
    agents: IDL.Func(
      [],
      [IDL.Vec(IDL.Record({ id: IDL.Nat64, name: IDL.Text, level: IDL.Text, expires_ns: IDL.Nat64 }))],
      ['query']
    ),
    remove_agent: IDL.Func([IDL.Nat64], [], []),
    drafts: IDL.Func(
      [],
      [IDL.Vec(IDL.Record({ to: IDL.Text, subject: IDL.Text, body: IDL.Text, written_by: IDL.Text }))],
      ['query']
    ),
  })

// What the app registered, which its id carries
export function clientOf(id) {
  if (!id.startsWith('c1.')) return null
  try {
    const bytes = atob(id.slice(3).replaceAll('-', '+').replaceAll('_', '/'))
    const client = JSON.parse(bytes)
    return Array.isArray(client.redirect_uris) ? client : null
  } catch {
    return null
  }
}

// Any port on this machine: RFC 8252
const withoutPort = (uri) =>
  /^http:\/\/(127\.0\.0\.1|localhost|\[::1\])(:\d*)?(\/|$)/.test(uri)
    ? uri.replace(/^(http:\/\/(?:127\.0\.0\.1|localhost|\[::1\]))(:\d*)?/, '$1')
    : null

export function registered(client, uri) {
  if (!uri.startsWith('https://') && withoutPort(uri) === null) return false
  return client.redirect_uris.some(
    (known) => known === uri || (withoutPort(uri) !== null && withoutPort(known) === withoutPort(uri))
  )
}
