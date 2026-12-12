/** Side panel: the plant's points grouped by equipment, and a clicked Tokyo building. */

interface Latest { value: number | boolean | null; quality: string; time: string; command: number | boolean | null }
interface PlantPoint {
  path: string; display: string; equipment: string; equipment_display: string;
  type: 'real' | 'bool'; unit: string | null; writable: boolean; latest?: Latest | null;
}
export interface PlantFeature extends GeoJSON.Feature<GeoJSON.Point> {
  properties: { name: string; generated: string; points: PlantPoint[] };
}

const esc = (s: unknown) => String(s ?? '').replace(/[&<>"']/g, (c) => `&#${c.charCodeAt(0)};`);

function fmt(p: PlantPoint): string {
  const v = p.latest?.value;
  if (v === null || v === undefined) return '–';
  if (p.type === 'bool') return v ? 'on' : 'off';
  const n = Number(v);
  const digits = Math.abs(n) >= 100 ? 0 : Math.abs(n) >= 10 ? 1 : 2;
  return `${n.toFixed(digits)}${p.unit ? ` ${p.unit}` : ''}`;
}

export function renderPlant(f: PlantFeature, live: boolean) {
  const el = document.getElementById('plant')!;
  const line = document.getElementById('source-line')!;
  const t = new Date(f.properties.generated);
  line.textContent = live
    ? `Live from the gateway, ${t.toLocaleTimeString()}`
    : `Recorded sample (${t.toISOString().slice(0, 16).replace('T', ' ')} UTC); add ?api=http://<bento-host>:8094 for live values`;
  const groups = new Map<string, PlantPoint[]>();
  for (const p of f.properties.points) {
    const key = p.equipment_display || p.equipment;
    groups.set(key, [...(groups.get(key) ?? []), p]);
  }
  let html = `<h2>${esc(f.properties.name)}</h2>`;
  for (const [eq, pts] of groups) {
    html += `<details open><summary>${esc(eq)}</summary><table>`;
    for (const p of pts) {
      const q = p.latest?.quality ?? 'none';
      html += `<tr class="q-${esc(q)}" title="/dev/bms/${esc(p.path)} (${esc(q)})"><td>${esc(p.display)}</td>` +
        `<td class="v">${esc(fmt(p))}${p.writable ? ' <span class="w" title="writable">✎</span>' : ''}</td></tr>`;
    }
    html += '</table></details>';
  }
  el.innerHTML = html;
}

/** Tokyo Cap-and-Trade tenant ratings, best first, with their map colour. */
export const RATINGS: [string, string][] = [
  ['S評価', '#14684c'], ['AAA評価', '#1f8a70'], ['AA評価', '#3f9fd8'], ['A評価', '#93b7d9'],
];

const LEGEND = `<table class="legend">${RATINGS.map(([r, c]) =>
  `<tr><td><span class="swatch" style="background:${c}"></span>${r.replace('評価', '')}</td></tr>`).join('')}</table>`;

export function renderTokyoIntro() {
  const el = document.getElementById('tokyo')!;
  el.innerHTML = `<h2>Tokyo Cap-and-Trade: rated tenants</h2>
    <p>Tenants that Tokyo rates on their energy saving (S best, then AAA, AA, A), matched to Project PLATEAU
    buildings. Each building is coloured by its best-rated tenant. Click one for its tenants.</p>${LEGEND}
    <p class="small">These buildings are where per-tenant metering through a gateway like this one pays off.</p>`;
}

export function renderTokyo(props: Record<string, unknown>) {
  const el = document.getElementById('tokyo')!;
  const list = (v: unknown): string[] => {
    let a: unknown[];
    if (Array.isArray(v)) a = v;
    else try { a = JSON.parse(String(v ?? '[]')); } catch { a = [v]; }
    return [...new Set(a.map(String))];
  };
  el.hidden = false;
  document.getElementById('plant')!.hidden = true;
  el.innerHTML = `<h2>${esc(props.plateau_name || props.plateau_building_id)}</h2>
    <p>${esc(props.plateau_town)}</p>
    <table>
      <tr><td>Height</td><td class="v">${esc(props.measured_height_m)} m</td></tr>
      <tr><td>Storeys</td><td class="v">${esc(props.storeys)}</td></tr>
      <tr><td>Ratings</td><td class="v">${esc(list(props.ratings).join(', '))}</td></tr>
    </table>
    <h3>Rated tenants</h3><ul>${list(props.tenants).map((t) => `<li>${esc(t)}</li>`).join('')}</ul>
    <p class="small">PLATEAU building ${esc(props.plateau_building_id)}</p>`;
}
