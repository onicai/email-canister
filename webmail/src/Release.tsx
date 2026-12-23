// The notice that a newer release of email-canister is out than the one this
// deployment runs, at the foot of the navigation: it stays there until the
// upgrade, and lies over nothing. A newer webmail that is already deployed,
// which only takes a reload, is Update.tsx's.

import { IconButton } from './Buttons'
import { Icon } from './Icon'

const REPOSITORY = 'https://github.com/onicai/email-canister'

export function ReleaseNotice({
  version,
  admin,
  onExpand,
}: {
  version: string // X.Y.Z, as newerRelease checked it
  admin: boolean
  onExpand?: () => void // in the folded rail, which has room for the icon only
}) {
  if (onExpand) {
    return (
      <div className="release-notice">
        <IconButton
          label={`Upgrade available: email-canister v${version}`}
          icon="upgrade"
          onClick={onExpand}
        />
      </div>
    )
  }
  const link = (path: string, text: string) => (
    <a href={`${REPOSITORY}/${path}`} target="_blank" rel="noreferrer">
      {text}
    </a>
  )
  return (
    <div className="release-notice" data-testid="release-notice">
      <Icon name="upgrade" />
      <p>
        Upgrade available: <span>email-canister v{version}.</span>{' '}
        {admin ? (
          <>
            See the {link(`releases/tag/v${version}`, 'release notes')} and the{' '}
            {link(`blob/v${version}/docs/upgrade-guide.md`, 'upgrade guide')}.
          </>
        ) : (
          'Please let your administrator know.'
        )}
      </p>
    </div>
  )
}
