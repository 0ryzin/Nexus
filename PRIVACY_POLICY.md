# NEXUS Privacy Policy

_Last updated: 1 December 2026_

This Privacy Policy explains how NEXUS (“NEXUS”, “the project”, or “we”) handles information when you use the NEXUS application and related project services. NEXUS is an independent, experimental game-library and integrated emulation environment.

This policy describes the documented data flows and features in the project. The implementation and available features may change between versions; this document should be reviewed against the actual release build before each release.

## 1. Information stored on your device

NEXUS is designed to keep much of its data locally. Depending on the features you use, local data may include:

- user/profile names, profile icons, colours, and preferences;
- game-library metadata, names, artwork selections, sorting, and custom organisation;
- playtime statistics and last-played information;
- controller layouts, graphics, emulation, and application settings;
- saves and save backups;
- shader data and other engine data;
- screenshots, recordings, imported mods, and other content you choose to add;
- diagnostic logs and crash information generated when the application or engine encounters a problem.

On Windows, documented default user data locations include the NEXUS folders under your user AppData locations. On Linux, data is stored in the applicable user data directory (including XDG locations). Portable mode may store data in the application folder. Exact locations can vary by version, operating system, and configuration.

Local logs may contain technical details such as paths, hardware or software information, error details, and other diagnostic context. Review logs and remove personal information before sharing them publicly.

## 2. Information sent to third-party services

NEXUS may connect to third-party services when you use optional or network-enabled features. The relevant third-party provider also processes information under its own privacy policy and terms.

### GitHub sign-in and synchronisation

The documented NEXUS Account feature uses GitHub OAuth/device sign-in and synchronises selected NEXUS data using private Gists in your own GitHub account. It does not require a NEXUS-operated account server for this documented GitHub-based flow.

If you connect GitHub, information involved may include:
- your GitHub account identity and profile information used to identify the signed-in account;
- an authentication token and refresh-token information stored locally to keep the connection working (the token storage is protected using the operating system's available protection, as documented for each platform);
- the NEXUS device name and device list/metadata;
- the NEXUS data categories you choose to synchronise, such as profile/user details, game-library choices, NEXUS preferences, amiibo metadata, and optionally emulation settings.

The synchronised items are stored in private Gists in your GitHub account. GitHub processes the account information, authentication, API requests, and stored Gist data under GitHub's own policies. Private Gists are not end-to-end encrypted by NEXUS; the documentation states that the synchronised content is readable by the service. Do not synchronise information you do not want stored with GitHub.

The documented sync feature does **not** upload game files, updates, DLC, console keys, firmware, shader caches, screenshots, recordings, or game saves. Imported amiibo dump files are not synchronised; only associated metadata is included.

You can disable synchronisation categories, turn synchronisation off for a device, sign out, remove linked devices, or revoke NEXUS access through your GitHub account settings. Signing out does not delete your local NEXUS data. Removing or deleting data from GitHub is subject to GitHub's interface and policies.

### Update checks and downloads

When update checking or updating is enabled or used, NEXUS may contact the configured update or download host (documented project releases and GitHub endpoints) to check version information, retrieve update files, and verify their integrity. The host may receive standard network request information such as IP address, request time, and user-agent or client details as part of its own server logs. Updates may be hosted by GitHub; GitHub's policies apply.

### Artwork, mod browsing, and other external content

When you browse, search, import, or download content from external services (where such features are available), your requests may be sent to those services. They may receive IP address, request information, search terms, or other data you provide. Third-party content is governed by the relevant service's privacy policy and terms.

### Links and third-party integrations

NEXUS may provide links or integrations to external websites and services. Visiting those sites or using those services is your choice, and their own policies govern their handling of information.

## 3. Telemetry and analytics

The project documentation does not describe a NEXUS-operated analytics or advertising service. This statement should be confirmed against the actual application and engine build before publication; if telemetry or analytics is introduced or enabled in a future version, this policy must be updated to describe what is collected, why, and how users can control it.

## 4. How information is used

Information is used as needed to:
- operate the application and its integrated emulation environment;
- remember profiles, settings, library organisation, and preferences;
- calculate and display playtime and other locally generated statistics;
- manage games, user-provided files, saves, mods, screenshots, and recordings;
- perform optional synchronisation between devices;
- check, download, and validate updates;
- provide troubleshooting information and diagnose errors or crashes;
- respond to support requests or issue reports you submit.

NEXUS does not describe automated profiling or decisions that produce legal or similarly significant effects about users.

## 5. Sharing and recipients

Information may be shared:
- with GitHub when you choose GitHub sign-in, private-Gist synchronisation, repository functions, or GitHub-hosted update downloads;
- with external providers you directly use for artwork, mod browsing, downloads, or other integrations;
- with the public when you voluntarily post an issue, discussion, pull request, or comment in a public repository. Do not include private data in public reports.

NEXUS does not sell personal information. The project does not operate a central NEXUS cloud-save service in the documented current implementation. Optional third-party features may change this.

## 6. Retention and deletion

Local information is retained on your device until you delete it, uninstall or remove it, or otherwise manage it. Uninstalling NEXUS may not remove all user data, depending on the installation and data-storage mode.

Synchronised information remains in your GitHub account's private Gists until you delete it or otherwise manage it through GitHub. Authentication access can be revoked through GitHub or NEXUS. Third-party providers may retain their own request logs or records under their policies.

You can manage or delete local profiles, data, saves, screenshots, recordings, and other content through NEXUS or your file system, subject to the available version features. Keep backups before deleting or changing data.

## 7. Security

NEXUS uses local storage and platform protections for certain sensitive authentication data, and network connections to supported services use HTTPS/TLS where documented. Security measures differ by platform and feature. No software or transmission method is guaranteed completely secure.

You should:
- keep NEXUS and your operating system up to date;
- protect your device and GitHub account;
- use backups for important data;
- avoid sharing logs without reviewing them;
- revoke third-party access when you no longer use it.

## 8. Children's privacy

NEXUS is not designed to collect personal information from children through a NEXUS-operated online account service. NEXUS may be used locally without an account, but optional third-party features (such as GitHub sign-in) are subject to the age requirements and terms of those services and applicable law. Parents or guardians should supervise a child's use of online integrations.

## 9. Your privacy rights and choices

Depending on where you live and the applicable law, you may have rights to access, correct, delete, restrict, object to, or receive a copy of personal information, and to withdraw consent where processing is based on consent.

Because much NEXUS data is stored locally or in your own GitHub account, you can often manage it directly in NEXUS, on your device, or through GitHub. For a privacy question or request concerning the project, contact us through the repository below. Do not post private information in a public issue.

## 10. International processing

GitHub and other external providers may process information in countries other than your own. Their privacy policies and applicable safeguards govern their processing. Review the provider policies before enabling those integrations.

## 11. Changes to this Policy

This Policy may be updated as NEXUS changes. The updated date at the top indicates the latest revision. Significant changes should be reflected in the documentation and, where appropriate, surfaced in the application.

## 12. Contact and complaints

For questions or requests about this Privacy Policy, use the NEXUS GitHub repository: https://github.com/0ryzin/Nexus

If you are in the United Kingdom and believe your personal information has been handled unlawfully, you may also complain to the Information Commissioner's Office (ICO): https://ico.org.uk/make-a-complaint/

Please do not post passwords, OAuth tokens, recovery codes, game files, console keys, firmware, or other sensitive information in public issues.
