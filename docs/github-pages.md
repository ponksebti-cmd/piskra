# Publish the Piskra website on GitHub Pages

The compiler and the website live in the same repository. The Pages workflow publishes **only** the static frontend from `website/`; it does not upload the compiler, runtime, benchmarks, or development server. No separate repository, npm dependencies, or personal token are required.

## Expected URLs

- Website: <https://ponksebti-cmd.github.io/piskra/>
- Documentation: <https://ponksebti-cmd.github.io/piskra/docs.html>
- Repository: <https://github.com/ponksebti-cmd/piskra>

This is a project site, so the `/piskra/` path is part of the URL. The website uses relative links and assets, so it works under that path without a separate build configuration.

## 1. Merge the website workflow into `main`

The workflow is [`.github/workflows/pages.yml`](../.github/workflows/pages.yml). It runs automatically on every push to `main` and can also be started manually. The workflow builds `dist/` from `website/` and uploads only `index.html`, `docs.html`, `styles.css`, `app.js`, `assets/`, and `.nojekyll`.

From the repository root, you can preview or build it locally:

```sh
npm run dev      # preview at http://localhost:3000
npm run build    # writes dist/; ignored by Git
```

No `npm install` is needed. The build uses Node.js built-ins only.

## 2. Enable GitHub Pages with GitHub Actions

1. Open **Settings → Pages** in the repository: <https://github.com/ponksebti-cmd/piskra/settings/pages>.
2. Under **Build and deployment → Source**, select **GitHub Actions** if it is not already selected.
3. Save the setting if GitHub shows a Save button.

A repository administrator must enable Pages once. The default `GITHUB_TOKEN` used by Actions cannot enable Pages for a repository, so select **GitHub Actions** manually as above if it is not already configured. Do not choose **Deploy from a branch**: that option only supports the repository root or `/docs`, while this site lives in `website/`.

## 3. Run or verify the deployment

After merging to `main`, open **Actions → Deploy website to GitHub Pages**: <https://github.com/ponksebti-cmd/piskra/actions/workflows/pages.yml>.

If no run started, click **Run workflow**, select `main`, and run it. The workflow has two jobs: **build** and **deploy**. The deploy job publishes to the `github-pages` environment and exposes the site URL in its output.

You can also inspect or trigger it with GitHub CLI:

```sh
gh workflow run pages.yml --ref main
gh run list --workflow pages.yml --limit 5
gh api repos/ponksebti-cmd/piskra/pages --jq '{html_url,build_type}'
```

## 4. Troubleshooting

- **404 after the first deployment:** wait for the workflow to finish and allow a few minutes for GitHub Pages to become available. Confirm the source is **GitHub Actions** and the run used `main`.
- **`Resource not accessible by integration` or Pages is not enabled:** a repository administrator should select **GitHub Actions** in Settings → Pages and rerun the workflow. The workflow already declares `pages: write` and `id-token: write`; no personal token should be added to the repository.
- **Assets are missing:** open the `/piskra/` project URL, not a bare domain path such as `https://ponksebti-cmd.github.io/assets/...`. Keep links relative, and verify `npm run build` produced `dist/index.html` and `dist/assets/`.
- **An old version is visible:** wait for the latest run to finish, then hard-refresh the browser. The website uses versioned CSS/JS URLs; bump those query strings when changing cached assets if necessary.

## Optional: custom domain

In **Settings → Pages → Custom domain**, enter your domain and configure DNS as GitHub instructs. For a project site, an apex domain typically uses GitHub's Pages IP records; a subdomain typically uses a CNAME pointing to `ponksebti-cmd.github.io`. Enable **Enforce HTTPS** after the certificate is ready. No frontend code changes are required for a custom domain.
