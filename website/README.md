# Piskra website

A dependency-free static site. The main page has feature highlights, interactive syntax-colored examples (including anonymous functions, arrows, and strings), accessible benchmark graphs with exact and historical data, and limitations; `docs.html` is a standalone guide covering fundamentals, control flow, collections, functions, arrows, string manipulation, concurrency, modules, and the CLI. The repository also has [Markdown guides](../docs/README.md) for fundamentals, functions, and strings.

From the repository root:

```sh
npm run dev
```

The preview server binds to `0.0.0.0:3000` and has no dependencies. The `website/` directory can also be served directly with `python3 -m http.server 3000 --bind 0.0.0.0 --directory website`. No external fonts or JavaScript packages are needed. Run `npm run build` to create `dist/` with only public files; `dist/` is ignored by Git. The C, Python and Go icon geometry comes from [Simple Icons](https://simpleicons.org/) (CC0-1.0); the Piskra monogram is local. Icons are decorative; chart labels and exact values are text.

## GitHub Pages

The repository includes a GitHub Actions workflow that publishes `dist/` to the `github-pages` environment on pushes to `main`. The expected project URL is <https://ponksebti-cmd.github.io/piskra/>. See the [GitHub Pages guide](../docs/github-pages.md) for setup, manual deployment, and troubleshooting. The compiler source stays in the repository and is not included in the Pages artifact.

The microbenchmark graphs use a matched Piskra/C/CPython/Go run: five sets of seven fresh processes per language. The concurrency graph uses four independent CPU-bound jobs and compares Piskra native tasks, C pthreads, Go goroutines and CPython processes against serial baselines; Python uses processes rather than GIL-bound threads. The application graphs use a separate matched Piskra/C/Go run of 11 fresh processes per language; Python is not part of that harness. Raw values are in `benchmarks/performance/results_go.json`, `benchmarks/performance/results_concurrency.json` and `benchmarks/mini_projects/results_go.json`; a compact download is served locally at `website/assets/benchmark-data.json`. The earlier Piskra/C/CPython microbenchmark figures from the repository README and the earlier Piskra/C application follow-up are preserved in the homepage’s historical disclosure.

Reproduce from the repository root after `make release` and with Go on `PATH` (Go 1.26.6 was used for the published comparison):

```sh
python3 benchmarks/performance/run.py --runs 7 --invocations 5 --micro-only
python3 benchmarks/performance/run.py --concurrency-only --runs 7 --invocations 5
python3 benchmarks/mini_projects/run.py --runs 11
```

The runners still work without Go; they skip that column if it is absent. The microbenchmark chart selector supports mouse, touch and keyboard; without JavaScript the recurrence graph and native exact-value disclosures remain available.
