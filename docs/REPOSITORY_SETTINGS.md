<!-- SPDX-License-Identifier: MIT -->
<!-- Copyright (c) 2026 mkduncan -->
# Repository Settings & Branch Protection Commands (`A3-08`)

> **Important:** GitHub Actions CI is currently paused by the repository owner to avoid billed Actions usage. **Do NOT apply branch protection requiring status checks while GitHub Actions is disabled**, or pushes and merges to `main` will be blocked. Run the commands below only after the owner explicitly re-enables GitHub Actions and fresh CI runs succeed on `main`.

## 1. Repository Metadata & Merge Hygiene

Enable automatic branch deletion on PR merge, disable unused Wiki/Projects tabs, set the portfolio homepage, and enable Dependabot security alerts & private vulnerability reporting:

```bash
# Disable wiki and projects; enable auto-delete head branches after PR merge; set homepage
gh api --method PATCH repos/mkduncan/TAKX-Audio-Codec \
  -f homepage="https://mkduncan.github.io" \
  -F has_wiki=false \
  -F has_projects=false \
  -F delete_branch_on_merge=true

# Enable Dependabot vulnerability alerts and automated security fixes
gh api --method PUT repos/mkduncan/TAKX-Audio-Codec/vulnerability-alerts
gh api --method PUT repos/mkduncan/TAKX-Audio-Codec/automated-security-fixes

# Enable private vulnerability reporting
gh api --method PUT repos/mkduncan/TAKX-Audio-Codec/private-vulnerability-reporting
```

## 2. Branch Protection for `main` (Run Only After CI Is Re-Enabled)

Requires pull requests with up-to-date status checks across Build & Test, Sanitizers, Code Quality, CodeQL, and Reference Compatibility, blocks force-pushes and branch deletion, and enforces rules for administrators as well:

```bash
gh api --method PUT repos/mkduncan/TAKX-Audio-Codec/branches/main/protection \
  --input - <<'EOF'
{
  "required_status_checks": {
    "strict": true,
    "contexts": [
      "Linux x64 (GCC)",
      "Linux x64 (Clang)",
      "Linux ARM64 (GCC)",
      "Linux x86 32-bit (GCC -m32)",
      "macOS ARM64 (AppleClang)",
      "Windows x64 (MSVC)",
      "Windows x86 32-bit (MSVC)",
      "ASan + UBSan (Linux Clang)",
      "Docs, Licensing & Format Audit",
      "Analyze (C++)",
      "Encoder Matrix Shard 0/3 (Linux + Wine)",
      "Encoder Matrix Shard 1/3 (Linux + Wine)",
      "Encoder Matrix Shard 2/3 (Linux + Wine)",
      "Decoder, Round-Trip, Loud-Stereo & takdecomp Matrix (Linux + Wine)"
    ]
  },
  "enforce_admins": true,
  "required_pull_request_reviews": {
    "dismiss_stale_reviews": true,
    "required_approving_review_count": 0
  },
  "restrictions": null,
  "required_linear_history": false,
  "allow_force_pushes": false,
  "allow_deletions": false
}
EOF
```

## 3. Verifying Actions Disabled Status (Pre-Push Safety Gate)

While GitHub Actions remains paused, verify `"enabled": false` before every push, tag, or release:

```bash
gh api repos/mkduncan/TAKX-Audio-Codec/actions/permissions
```
