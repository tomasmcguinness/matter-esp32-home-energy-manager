// What the house is drawing right now and what it costs, per load. Served by
// GET /api/cost/now, which prices it like the daily cost on the Power tab:
// import the house uses costs the current tariff slot's price, the battery's
// output costs what its grid charge cost, and solar is free. That cost is
// shared across the loads by their share of consumption.

import { useEffect, useRef, useState, type CSSProperties, type MouseEvent } from 'react'
import { providerWarning,
  type TariffDay, SLOT_MINUTES, currentSlot, fmtMoney, fmtRate, fmtUnitPrice, localDateString, slotPrice, useCostSlots, useLiveCost,
} from './tariff'

// Validated together with PAID_COLOR (dataviz validate_palette.js, light surface).
// The grid's slate also draws the tariff, which is the grid's price.
const SOURCE_COLORS = { solar: '#d97706', battery: '#0d9488', grid: '#64748b' }
const SOURCE_LABELS = { solar: 'Solar', battery: 'Battery', grid: 'Grid' }

const card: CSSProperties = { border: '1px solid #e2e8f0', borderRadius: 8, padding: '12px 16px', background: '#fff' }
const muted: CSSProperties = { fontSize: 12, color: '#64748b' }

function fmtW(w: number): string {
  return Math.abs(w) >= 1000 ? `${(w / 1000).toFixed(2)} kW` : `${Math.round(w)} W`
}

function Tile({ label, value, sub }: { label: string; value: string; sub?: string }) {
  return (
    <div style={{ ...card, flex: '1 1 160px' }}>
      <div style={muted}>{label}</div>
      <div style={{ fontSize: 24, fontWeight: 600, color: '#1e293b', fontVariantNumeric: 'tabular-nums' }}>{value}</div>
      {sub && <div style={muted}>{sub}</div>}
    </div>
  )
}

// Today's tariff, refetched every 5 minutes (the Commodity Price cluster can
// revise a slot during the day). null until loaded.
function useTariffToday(): TariffDay | null {
  const [day, setDay] = useState<TariffDay | null>(null)
  useEffect(() => {
    const load = () => {
      fetch(`/api/tariff?date=${localDateString(new Date())}`)
        .then(r => r.ok ? r.json() : Promise.reject())
        .then((d: TariffDay) => setDay(d))
        .catch(() => { })
    }
    load()
    const timer = setInterval(load, 5 * 60 * 1000)
    return () => clearInterval(timer)
  }, [])
  return day
}

// The price panel, then a strip each for solar and the battery, sharing one time axis.
const C_PAD = { top: 18, right: 12, bottom: 24, left: 52 }
const PRICE_H = 150
const STRIP_H = 44
const STRIP_GAP = 30 // room for a strip's title
const PRICE_COLOR = SOURCE_COLORS.grid
const PAID_COLOR = '#2563eb'
const NOW_COLOR = '#334155'

// Round price ticks (0.05, 0.1, ...) spanning lo..hi in at most 4 steps.
function priceTicks(lo: number, hi: number): number[] {
  const span = hi - lo || 1
  const steps = [0.01, 0.02, 0.05, 0.1, 0.2, 0.5, 1, 2, 5, 10]
  const step = steps.find(st => span / st <= 4) ?? Math.pow(10, Math.ceil(Math.log10(span / 4)))
  const ticks: number[] = []
  for (let t = Math.floor(lo / step) * step; t < hi + step - 1e-9; t += step) ticks.push(Math.round(t / step) * step)
  return ticks
}

// A cost per kWh worked out by the HEM (not a provider price), to 3 decimals.
function fmtDerivedPrice(price: number, currency?: number): string {
  return `${fmtMoney(price, currency, 2, 3)}/kWh`
}

function slotTime(slot: number): string {
  const m = slot * SLOT_MINUTES
  return `${String(Math.floor(m / 60) % 24).padStart(2, '0')}:${String(m % 60).padStart(2, '0')}`
}

// Step paths through contiguous runs of non-null values, one per run.
function stepRuns(values: (number | null)[], x: (i: number) => number, y: (v: number) => number): { start: number; line: string }[] {
  const runs: { start: number; line: string }[] = []
  let start = -1
  let line = ''
  values.forEach((v, i) => {
    if (v === null) return
    if (start < 0) { start = i; line = `M${x(i).toFixed(1)},${y(v).toFixed(1)}` }
    else line += ` V${y(v).toFixed(1)}`
    line += ` H${x(i + 1).toFixed(1)}`
    if (i === values.length - 1 || values[i + 1] === null) {
      runs.push({ start, line })
      start = -1
    }
  })
  return runs
}

// The tariff's price per kWh for each 15-minute slot today, as a step line, and
// what was actually paid per kWh used in each slot so far (lower where solar or
// the battery covered the house). Below it, on the same time axis, strips for
// solar generation (kW) and the battery's charge (%), so the price can be read
// against them. Unpriced slots break the price lines; a marker shows the slot in
// force now; hovering a slot shows all of its values.
function UnitPriceChart({ day, paid, solarKw, socPct }: {
  day: TariffDay
  paid: (number | null)[]
  solarKw: (number | null)[]
  socPct: (number | null)[]
}) {
  const [hover, setHover] = useState<number | null>(null)
  // Drawn at the container's pixel width so text stays legible on a phone.
  const box = useRef<HTMLDivElement>(null)
  const [width, setWidth] = useState(800)
  useEffect(() => {
    const el = box.current
    if (!el) return
    const ro = new ResizeObserver(([e]) => setWidth(Math.max(280, Math.round(e.contentRect.width))))
    ro.observe(el)
    return () => ro.disconnect()
  }, [])

  const slots = day.slots.length
  const prices = day.slots.map((_, i) => slotPrice(day, i))
  const known = prices.filter((p): p is number => p !== null)
  if (known.length === 0) return <div style={muted}>No prices published for today yet.</div>

  const C_W = width
  const C_PLOT_W = C_W - C_PAD.left - C_PAD.right
  const x = (i: number) => C_PAD.left + (i / slots) * C_PLOT_W

  // Price panel.
  const paidKnown = paid.filter((p): p is number => p !== null)
  const hasPaid = paidKnown.length > 0
  const yTicks = priceTicks(Math.min(0, ...known, ...paidKnown), Math.max(...known, ...paidKnown))
  const yMin = yTicks[0]
  const yMax = yTicks[yTicks.length - 1]
  const priceTop = C_PAD.top
  const y = (p: number) => priceTop + PRICE_H - ((p - yMin) / (yMax - yMin)) * PRICE_H
  // The tariff gets a light fill under its line; what was paid is a line alone.
  const base = y(Math.max(0, yMin)).toFixed(1)
  const runs = stepRuns(prices, x, y).map(r => ({ line: r.line, area: `${r.line} V${base} H${x(r.start).toFixed(1)} Z` }))
  const paidRuns = stepRuns(paid, x, y)

  // Strips, each shown only when there is something to draw.
  const solarMax = Math.max(0, ...solarKw.filter((v): v is number => v !== null))
  const hasSolar = solarMax > 0
  const hasBattery = socPct.some(v => v !== null)
  let next = priceTop + PRICE_H
  const solarTop = hasSolar ? (next += STRIP_GAP) : 0
  if (hasSolar) next += STRIP_H
  const batteryTop = hasBattery ? (next += STRIP_GAP) : 0
  if (hasBattery) next += STRIP_H
  const plotBottom = next
  const C_H = plotBottom + C_PAD.bottom

  const solarScale = Math.ceil(solarMax * 2) / 2 || 1 // round up to 0.5 kW
  const ySolar = (kw: number) => solarTop + STRIP_H - (kw / solarScale) * STRIP_H
  const yBattery = (pct: number) => batteryTop + STRIP_H - (pct / 100) * STRIP_H
  const stripArea = (values: (number | null)[], yf: (v: number) => number, bottom: number) =>
    stepRuns(values, x, yf).map(r => ({ line: r.line, area: `${r.line} V${bottom} H${x(r.start).toFixed(1)} Z` }))
  const solarRuns = hasSolar ? stripArea(solarKw, ySolar, solarTop + STRIP_H) : []
  const batteryRuns = hasBattery ? stripArea(socPct, yBattery, batteryTop + STRIP_H) : []

  const now = currentSlot()
  const nowPrice = prices[now]
  const cheapest = Math.min(...known)
  const dearest = Math.max(...known)
  const fmtTick = (p: number) => fmtMoney(p, day.currency)
  const hourStep = C_PLOT_W < 500 ? 6 : 3
  const hours = Array.from({ length: 24 / hourStep + 1 }, (_, k) => k * hourStep)

  const onMove = (e: MouseEvent<SVGSVGElement>) => {
    const r = e.currentTarget.getBoundingClientRect()
    const vx = e.clientX - r.left
    const i = Math.floor(((vx - C_PAD.left) / C_PLOT_W) * slots)
    setHover(i >= 0 && i < slots ? i : null)
  }
  const at = <T,>(arr: (T | null)[]) => (hover !== null ? arr[hover] ?? null : null)
  const hp = at(prices)
  const hpaid = at(paid)
  const hsolar = at(solarKw)
  const hsoc = at(socPct)
  // Beside the hovered slot, on the side with more room, so it never hides the point.
  const tipRight = hover !== null && hover >= slots / 2
  const tipX = hover !== null ? x(hover + 0.5) : 0

  const stripTitle = (top: number, label: string, color: string) => (
    <g>
      <rect x={C_PAD.left} y={top - 17} width={8} height={8} rx={2} fill={color} />
      <text x={C_PAD.left + 13} y={top - 9} fontSize={11} fill="#475569">{label}</text>
    </g>
  )
  const stripScale = (top: number, max: string) => (
    <g>
      <line x1={C_PAD.left} y1={top + STRIP_H} x2={C_PAD.left + C_PLOT_W} y2={top + STRIP_H} stroke="#e2e8f0" />
      <line x1={C_PAD.left} y1={top} x2={C_PAD.left + C_PLOT_W} y2={top} stroke="#f1f5f9" />
      <text x={C_PAD.left - 6} y={top + 4} textAnchor="end" fontSize={11} fill="#94a3b8">{max}</text>
      <text x={C_PAD.left - 6} y={top + STRIP_H + 4} textAnchor="end" fontSize={11} fill="#94a3b8">0</text>
    </g>
  )

  return (
    <div ref={box} style={{ position: 'relative' }}>
      <div style={{ display: 'flex', flexWrap: 'wrap', gap: '4px 16px', fontSize: 13, color: '#475569', marginBottom: 8 }}>
        {nowPrice !== null && <span>Now <strong>{fmtUnitPrice(nowPrice, day.currency)}</strong></span>}
        <span>Cheapest {fmtUnitPrice(cheapest, day.currency)}</span>
        <span>Dearest {fmtUnitPrice(dearest, day.currency)}</span>
      </div>
      {hasPaid && (
        <div style={{ display: 'flex', flexWrap: 'wrap', gap: '4px 16px', fontSize: 12, color: '#475569', marginBottom: 4 }}>
          <span style={{ display: 'inline-flex', alignItems: 'center', gap: 6 }}>
            <span style={{ width: 14, height: 2, background: PRICE_COLOR }} />Tariff
          </span>
          <span style={{ display: 'inline-flex', alignItems: 'center', gap: 6 }}>
            <span style={{ width: 14, height: 2, background: PAID_COLOR }} />What you paid
          </span>
        </div>
      )}
      <svg width={C_W} height={C_H} style={{ display: 'block', fontFamily: 'inherit' }}
        onMouseMove={onMove} onMouseLeave={() => setHover(null)} role="img"
        aria-label={`Price per kWh across today, from ${fmtUnitPrice(cheapest, day.currency)} to ${fmtUnitPrice(dearest, day.currency)}${hasSolar ? ', with solar generation' : ''}${hasBattery ? ' and battery charge' : ''}`}>
        {yTicks.map(t => (
          <g key={t}>
            <line x1={C_PAD.left} y1={y(t)} x2={C_PAD.left + C_PLOT_W} y2={y(t)} stroke="#e2e8f0" strokeWidth={1} />
            <text x={C_PAD.left - 6} y={y(t) + 4} textAnchor="end" fontSize={11} fill="#94a3b8">{fmtTick(t)}</text>
          </g>
        ))}
        {runs.map((r, i) => (
          <g key={i}>
            <path d={r.area} fill={PRICE_COLOR} fillOpacity={0.1} stroke="none" />
            <path d={r.line} fill="none" stroke={PRICE_COLOR} strokeWidth={2} strokeLinejoin="round" />
          </g>
        ))}
        {paidRuns.map((r, i) => (
          <path key={`paid-${i}`} d={r.line} fill="none" stroke={PAID_COLOR} strokeWidth={2} strokeLinejoin="round" />
        ))}

        {hasSolar && (
          <g>
            {stripTitle(solarTop, 'Solar generation', SOURCE_COLORS.solar)}
            {stripScale(solarTop, `${solarScale} kW`)}
            {solarRuns.map((r, i) => (
              <g key={`solar-${i}`}>
                <path d={r.area} fill={SOURCE_COLORS.solar} fillOpacity={0.18} stroke="none" />
                <path d={r.line} fill="none" stroke={SOURCE_COLORS.solar} strokeWidth={2} strokeLinejoin="round" />
              </g>
            ))}
          </g>
        )}
        {hasBattery && (
          <g>
            {stripTitle(batteryTop, 'Battery charge', SOURCE_COLORS.battery)}
            {stripScale(batteryTop, '100%')}
            {batteryRuns.map((r, i) => (
              <g key={`soc-${i}`}>
                <path d={r.area} fill={SOURCE_COLORS.battery} fillOpacity={0.18} stroke="none" />
                <path d={r.line} fill="none" stroke={SOURCE_COLORS.battery} strokeWidth={2} strokeLinejoin="round" />
              </g>
            ))}
          </g>
        )}

        {now < slots && (
          <g>
            <line x1={x(now + 0.5)} y1={priceTop} x2={x(now + 0.5)} y2={plotBottom} stroke={NOW_COLOR} strokeWidth={1} strokeDasharray="3 3" />
            <text x={x(now + 0.5)} y={priceTop - 4} textAnchor="middle" fontSize={11} fill={NOW_COLOR}>Now</text>
          </g>
        )}
        {hover !== null && (
          <g pointerEvents="none">
            <rect x={x(hover)} y={priceTop} width={x(hover + 1) - x(hover)} height={plotBottom - priceTop} fill="#0f172a" fillOpacity={0.05} />
            {hp !== null && <circle cx={x(hover + 0.5)} cy={y(hp)} r={4} fill="#fff" stroke={PRICE_COLOR} strokeWidth={2} />}
            {hpaid !== null && <circle cx={x(hover + 0.5)} cy={y(hpaid)} r={4} fill="#fff" stroke={PAID_COLOR} strokeWidth={2} />}
            {hasSolar && hsolar !== null && <circle cx={x(hover + 0.5)} cy={ySolar(hsolar)} r={4} fill="#fff" stroke={SOURCE_COLORS.solar} strokeWidth={2} />}
            {hasBattery && hsoc !== null && <circle cx={x(hover + 0.5)} cy={yBattery(hsoc)} r={4} fill="#fff" stroke={SOURCE_COLORS.battery} strokeWidth={2} />}
          </g>
        )}
        {hours.map(h => (
          <text key={h} x={x((h * 60) / SLOT_MINUTES)} y={C_H - 6} fontSize={11} fill="#94a3b8"
            textAnchor={h === 0 ? 'start' : h === 24 ? 'end' : 'middle'}>
            {String(h % 24).padStart(2, '0')}:00
          </text>
        ))}
      </svg>
      {hover !== null && (
        <div style={{
          position: 'absolute', top: 40, left: tipRight ? tipX - 10 : tipX + 10, transform: tipRight ? 'translateX(-100%)' : undefined,
          pointerEvents: 'none', background: '#fff', border: '1px solid #e2e8f0', borderRadius: 6,
          boxShadow: '0 2px 8px rgba(15,23,42,.12)', padding: '4px 8px', fontSize: 12, whiteSpace: 'nowrap', color: '#1e293b',
        }}>
          <div style={{ color: '#64748b' }}>{slotTime(hover)}–{slotTime(hover + 1)}</div>
          <div><span style={{ color: '#64748b' }}>Tariff </span><strong>{hp !== null ? fmtUnitPrice(hp, day.currency) : 'No price'}</strong></div>
          {hpaid !== null && <div><span style={{ color: '#64748b' }}>Paid </span><strong>{fmtDerivedPrice(hpaid, day.currency)}</strong></div>}
          {hasSolar && hsolar !== null && <div><span style={{ color: '#64748b' }}>Solar </span><strong>{hsolar.toFixed(2)} kW</strong></div>}
          {hasBattery && hsoc !== null && <div><span style={{ color: '#64748b' }}>Battery </span><strong>{Math.round(hsoc)}%</strong></div>}
        </div>
      )}
    </div>
  )
}

export default function Cost() {
  const live = useLiveCost()
  const tariff = useTariffToday()
  const costSlots = useCostSlots()

  if (!live) return <div className="mt-4" style={muted}>Loading…</div>
  if (!live.available) {
    return (
      <div className="mt-4" style={card}>
        <div style={{ fontWeight: 600, color: '#1e293b' }}>No live grid reading</div>
        <div style={muted}>The running cost needs the grid meter to be reporting.</div>
      </div>
    )
  }

  const warning = providerWarning(tariff)
  const { currency, priced } = live
  const consumption = live.consumption_w ?? 0
  const sources = live.sources_w ?? { grid: 0, solar: 0, battery: 0 }
  const rows = [
    ...(live.loads ?? []).map(l => ({ key: l.id, name: l.name, power: l.power_w, cost: l.cost_per_hour })),
    ...(live.unmonitored ? [{ key: '__unmonitored', name: 'Everything else', power: live.unmonitored.power_w, cost: live.unmonitored.cost_per_hour }] : []),
  ].sort((a, b) => (b.cost ?? -1) - (a.cost ?? -1) || (b.power ?? -1) - (a.power ?? -1))
  // What was paid per kWh in each slot so far today. Slots with next to no use
  // would give a meaningless price, and slots still to come have none.
  const nowSlot = currentSlot()
  const slotData = costSlots?.slots ?? []
  const paid: (number | null)[] = slotData.map((sl, i) =>
    sl.cost !== undefined && i <= nowSlot && sl.kwh >= 0.001 ? sl.cost / sl.kwh : null)
  // Average solar generation in each 15-minute slot so far, and the battery's charge.
  const solarKw: (number | null)[] = slotData.map((sl, i) => (i <= nowSlot ? sl.solar_kwh * 4 : null))
  const socPct: (number | null)[] = slotData.map((sl, i) => (i <= nowSlot ? sl.soc_pct ?? null : null))
  const exporting = (live.export_w ?? 0) > 0
  // More is imported than the house uses: the inverter is charging the battery from the grid.
  const gridCharging = (live.import_w ?? 0) > consumption + 1

  return (
    <div className="mt-4" style={{ display: 'flex', flexDirection: 'column', gap: 16 }}>
      {warning && (
        <div role="status" style={{ padding: '10px 14px', background: '#fffbeb', border: '1px solid #fcd34d', borderRadius: 8, fontSize: 13, color: '#92400e' }}>
          {warning}
        </div>
      )}
      <div style={{ display: 'flex', flexWrap: 'wrap', gap: 12 }}>
        <Tile
          label="Running cost now"
          value={priced && live.cost_per_hour !== undefined ? fmtRate(live.cost_per_hour, currency) : '—'}
          sub={priced ? `Grid import ${fmtW(live.import_w ?? 0)}` : 'No price for the current slot'}
        />
        <Tile
          label="Effective price"
          value={priced && live.effective_price !== undefined ? fmtDerivedPrice(live.effective_price, currency) : '—'}
          sub={priced && live.price !== undefined ? `Tariff ${fmtUnitPrice(live.price, currency)}` : undefined}
        />
        <Tile
          label="House consumption"
          value={fmtW(consumption)}
          sub={exporting ? `Exporting ${fmtW(live.export_w ?? 0)}` : undefined}
        />
      </div>

      {tariff?.assigned && (
        <div style={card}>
          <div style={{ fontWeight: 600, color: '#1e293b', marginBottom: 8 }}>Unit price today</div>
          <UnitPriceChart day={tariff} paid={paid} solarKw={solarKw} socPct={socPct} />
        </div>
      )}

      <div style={card}>
        <div style={{ fontWeight: 600, color: '#1e293b', marginBottom: 8 }}>Where the power is coming from</div>
        {consumption > 0 ? (
          <>
            <div style={{ display: 'flex', height: 14, borderRadius: 7, overflow: 'hidden', background: '#f1f5f9' }}>
              {(['solar', 'battery', 'grid'] as const).map(k => sources[k] > 0 && (
                <div key={k} title={`${SOURCE_LABELS[k]} ${fmtW(sources[k])}`}
                  style={{ width: `${(sources[k] / consumption) * 100}%`, background: SOURCE_COLORS[k] }} />
              ))}
            </div>
            <div style={{ display: 'flex', flexWrap: 'wrap', gap: '4px 16px', marginTop: 8, fontSize: 13 }}>
              {(['solar', 'battery', 'grid'] as const).map(k => (
                <span key={k} style={{ display: 'inline-flex', alignItems: 'center', gap: 6 }}>
                  <span style={{ width: 10, height: 10, borderRadius: 2, background: SOURCE_COLORS[k] }} />
                  {SOURCE_LABELS[k]} {fmtW(sources[k])} ({Math.round((sources[k] / consumption) * 100)}%)
                  {k === 'battery' && priced && live.battery_price !== undefined && sources.battery > 0 && (
                    <span style={{ color: '#64748b' }}> at {fmtDerivedPrice(live.battery_price, currency)}</span>
                  )}
                </span>
              ))}
            </div>
          </>
        ) : <div style={muted}>Nothing is being drawn.</div>}
        {gridCharging && (
          <div style={{ ...muted, marginTop: 8 }}>
            The battery is charging from the grid
            {priced && live.battery_charge_cost_per_hour !== undefined && <> ({fmtRate(live.battery_charge_cost_per_hour, currency)})</>}.
            That cost is stored with the charge and paid by whatever the battery powers later.
          </div>
        )}
      </div>

      <div style={card}>
        <div style={{ fontWeight: 600, color: '#1e293b', marginBottom: 8 }}>By load</div>
        <table className="table table-sm mb-0" style={{ fontSize: 14 }}>
          <thead>
            <tr>
              <th>Load</th>
              <th style={{ textAlign: 'right' }}>Power</th>
              <th style={{ textAlign: 'right' }}>Cost</th>
              <th style={{ textAlign: 'right' }}>Per day at this rate</th>
            </tr>
          </thead>
          <tbody>
            {rows.map(r => (
              <tr key={r.key}>
                <td>{r.name}</td>
                <td style={{ textAlign: 'right', fontVariantNumeric: 'tabular-nums', whiteSpace: 'nowrap' }}>{r.power !== undefined ? fmtW(r.power) : '—'}</td>
                <td style={{ textAlign: 'right', fontVariantNumeric: 'tabular-nums', whiteSpace: 'nowrap' }}>{r.cost !== undefined ? fmtRate(r.cost, currency) : '—'}</td>
                <td style={{ textAlign: 'right', fontVariantNumeric: 'tabular-nums', color: '#64748b' }}>{r.cost !== undefined ? fmtMoney(r.cost * 24, currency) : '—'}</td>
              </tr>
            ))}
          </tbody>
        </table>
        {live.complete === false && <div style={{ ...muted, marginTop: 8 }}>Some meters haven't reported yet.</div>}
      </div>

      <div style={muted}>
        Grid power the house uses costs the tariff price in force. Power from the battery costs what its grid charge cost, so
        off-peak charge carries its cheap price into the day; the share of the battery charged from solar is free, as is solar
        used directly. The total is shared across the loads by how much each is drawing. Updates every 10 seconds.
      </div>
    </div>
  )
}
