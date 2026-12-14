# Plant twin

The plant as the gateway's live OpenUSD stage, in the browser: three.js 0.187.0 and its `USDLoader`. The stage
is made on QNX by `gateway/usdd` ([docs/usd.md](../../docs/usd.md)); this page only shows it.

- Loads `view.usda` (the flattened stage without point attributes) and `values.json` every 5 s.
- An isometric scene with shadows: each piece of equipment is its low-poly model from the stage
  (`tools/pointgen/models.py`) in its own colours, with a lamp in its status colour: ok, stale, fault (a point in comm
  failure, out of range or invalid), alarm (usdd's alarm rules), no data yet. Walls are see-through and can be hidden;
  dots run along the chilled-water loop and the water-supply line at speeds that follow the measured flows. The
  roof is hidden until you show it; the basement view hides what is above it.
- Cards joined to their equipment by leader lines with the main values; a top bar with what needs a look, outside
  weather, the SA1 price and demand, and views per room; a dock with Now, Forecast, Alarms and Health.
- Click a part or a card for all its points: value, units, quality, age.
- **Replay 24 h:** the same scene from the history store (one sample a minute, from the twin updater in
  `host/bento`), with play at 60× or 600× and a time line that is grey where nothing was recorded (gateway or network
  down: every point shows no data). Alarms follow the point file's rules (`<site>-alarms.json` from `pointgen`), as
  usdd's do. `?site=` picks another site's history (default `demo-plant`).

usdd answers only the addresses in its allow list, so the browser never talks to it: `vite preview` proxies
`/usd/*` to it from this host, and `/bento/*` to the twin updater (port 8093) for the replay.

## Run

```bash
cd host/twin
npm ci
npm run build
USDD=http://<gateway>:8098 BENTO=http://<bento host>:8093 npx vite preview --host 0.0.0.0 --port 8099
```

Open `http://<host>:8099/`. `/?sample` shows the recording in `public/sample/` (values and stage of 19 Nov 2026; AHU-1, the
basement leak sensor and the air-quality feed had no data that day, so `values.json` fills them in by hand),
no gateway needed (no replay).

`http://<host>:8099/operator.html` is the ANSI/ISA-101 operator workstation backed by `host/ops/server.mjs` (Overview,
ISA-18.2 Alarms, Heating hot water priority array & override cost, the override register with review times
and OVERDUE escalation, Events). Open `/operator.html?sample` for
an interactive offline demo without a gateway.

## Credits

The sample holds simulated plant values and outside feeds:

- Weather and air quality data by [Open-Meteo.com](https://open-meteo.com/), licensed
  [CC BY 4.0](https://creativecommons.org/licenses/by/4.0/).
- Electricity price and demand: Source: AEMO (Australian Energy Market Operator),
  [NEMWEB DispatchIS reports](https://nemweb.com.au/Reports/Current/DispatchIS_Reports/), used under AEMO's
  [copyright permissions](https://www.aemo.com.au/privacy-and-legal-notices/copyright-permissions).
