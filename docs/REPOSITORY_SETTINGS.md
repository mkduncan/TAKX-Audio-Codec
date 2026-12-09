<!-- SPDX-License-Identifier: MIT -->
<!-- Copyright (c) 2026 mkduncan -->
# Repository Settings & Branch Protection Commands (`A3-08`)

This document records the exact `gh api` commands for repository hygiene, security alerts, and `main` branch protection. Context names in §2 match the live GitHub Actions job names in `.github/workflows/{ci,matrix_compat,codeql}.yml`.

> **Note:** Apply branch protection only with explicit repository owner authorization and while GitHub Actions is enabled (`"enabled": true`).

## 1. Repository Metadata & Merge Hygiene

Enable automatic branch deletion on PR merge, disable unused Wiki/Projects tabs, set the portfolio homepage, and enable Dependabot security alerts & private vulnerability reporting:

```bash
# Disable wiki and projects; enable auto-delete head branches after PR merge; set homepage
gh api --method PATCH repos/mkduncan/TAKX-Audio-Codec \
  -f homepage="https://mkduncan.github.io/#takx" \
  -F has_wiki=false \
  -F has_projects=false \
  -F delete_branch_on_merge=true

# Enable Dependabot vulnerability alerts and automated security fixes
gh api --method PUT repos/mkduncan/TAKX-Audio-Codec/vulnerability-alerts
gh api --method PUT repos/mkduncan/TAKX-Audio-Codec/automated-security-fixes

# Enable private vulnerability reporting
gh api --method PUT repos/mkduncan/TAKX-Audio-Codec/private-vulnerability-reporting
```

## 2. Branch Protection for `main`

Requires pull requests with up-to-date status checks across Build & Test (all 7 platform targets, ASan+UBSan, Code Quality, Code Coverage, and all 6 consumer jobs), CodeQL, and TAK 2.3.3 Reference Compatibility (all 4 Wine matrix jobs), blocks force-pushes and branch deletion, and enforces rules for administrators:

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
      "Linux x86 32-bit (GCC)",
      "macOS ARM64",
      "Windows x64 (MSVC)",
      "Windows x86 (MSVC)",
      "Linux ASan + UBSan Fuzzing (Clang)",
      "Code Quality (Docs, Format, Tidy, README Build Commands)",
      "Code Coverage (Linux Clang llvm-cov)",
      "Library Consumer (find_package - Linux x64)",
      "Library Consumer (find_package - macOS ARM64)",
      "Library Consumer (find_package - Windows x64)",
      "Library Consumer (FetchContent - Linux x64)",
      "Library Consumer (FetchContent - macOS ARM64)",
      "Library Consumer (FetchContent - Windows x64)",
      "Analyze (C++)",
      "Encoder Matrix Shard 0/3 (Linux + Wine)",
      "Encoder Matrix Shard 1/3 (Linux + Wine)",
      "Encoder Matrix Shard 2/3 (Linux + Wine)",
      "Decoder, Loud Stereo & Integrity Matrix (Linux + Wine)"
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

## 3. Verifying GitHub Actions Permissions

```bash
gh api repos/mkduncan/TAKX-Audio-Codec/actions/permissions
```
