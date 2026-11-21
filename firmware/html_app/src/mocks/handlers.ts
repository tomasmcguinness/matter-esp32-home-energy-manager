import { http, HttpResponse, ws } from 'msw'
import type { Device } from '../Devices'
import type { OpenAdrConfig, OpenAdrStatus } from '../OpenAdr'

export type Settings = {
  name: string
}

let settings: Settings = { name: 'Home Energy Manager' }

type NodeConfig = { id: string; x: number; y: number; settings: Record<string, unknown> }
type EdgeConfig = { id: string; source: string; target: string; sourceHandle?: string; targetHandle?: string }

// Seed a small topology so the Power page has connected nodes to render in dev:
// a consumer unit fed by a grid meter, with an oven (running), a dishwasher
// (standby) and a kettle (off) on circuits 1-3, and a tariff device wired to the
// CU's tariff handle.
let nodeConfigs: NodeConfig[] = [
  { id: 'consumer_unit', x: 0, y: 0, settings: { label: 'Consumer Unit', type: 'consumerUnit', deletable: false } },
  { id: 'grid_meter', x: -220, y: 0, settings: { label: 'Grid Meter', type: 'device', nodeId: 30001, endpointId: 1 } },
  { id: 'node_11', x: 260, y: -40, settings: { name: 'Oven', label: 'Oven', type: 'appliance', nodeId: 20001, endpointId: 1, excludeFromScheduling: true } },
  // Metered by a plug, and linked to the bridged dishwasher for its program and phase.
  { id: 'node_12', x: 260, y: 80, settings: { name: 'Dishwasher', label: 'Dishwasher', type: 'appliance', nodeId: 20002, endpointId: 1,
    device: { nodeId: 50001, endpointId: 3, deviceType: 0x0075, label: 'Bosch Dishwasher' } } },
  { id: 'node_13', x: 260, y: 200, settings: { name: 'Kettle', label: 'Kettle', type: 'appliance', nodeId: 20003, endpointId: 1, excludeFromLearning: true } },
  { id: 'tariff', x: -220, y: 120, settings: { label: 'Energy Tariff', type: 'tariff', nodeId: 40001, endpointId: 1 } },
]
let edgeConfigs: EdgeConfig[] = [
  { id: 'grid_meter-power-out-consumer_unit-grid', source: 'grid_meter', target: 'consumer_unit', sourceHandle: 'power-out', targetHandle: 'grid' },
  { id: 'consumer_unit-circuit_1-node_11-power-in', source: 'consumer_unit', target: 'node_11', sourceHandle: 'circuit_1', targetHandle: 'power-in' },
  { id: 'consumer_unit-circuit_2-node_12-power-in', source: 'consumer_unit', target: 'node_12', sourceHandle: 'circuit_2', targetHandle: 'power-in' },
  { id: 'consumer_unit-circuit_3-node_13-power-in', source: 'consumer_unit', target: 'node_13', sourceHandle: 'circuit_3', targetHandle: 'power-in' },
  { id: 'tariff-tariff-out-consumer_unit-tariff', source: 'tariff', target: 'consumer_unit', sourceHandle: 'tariff-out', targetHandle: 'tariff' },
]

// Initial ActivePower (mW) for nodes that shouldn't read the default 1 kW: the
// dishwasher idles just under its learned standby, the kettle is off.
const mockPowerMw: Record<string, number> = { node_12: 6000, node_13: 0 }

// Mock time-of-use tariff, in 1e-5 GBP per kWh (decimals = 5): off-peak
// 00:30-05:30, peak 16:00-19:00, standard otherwise. Days before the tariff was
// "assigned" have no prices, so the usage history shows a partial cost.
const TARIFF_DAYS_OF_HISTORY = 20
function mockTariffPrice(slot: number): number {
  const minute = slot * 15
  if (minute >= 30 && minute < 330) return 7500
  if (minute >= 960 && minute < 1140) return 35000
  return 24500
}

let devices: Device[] = [
  {
    nodeId: 10000,
    vendorName: 'Solax',
    productName: 'Hybrid Inverter',
    // Mirrors a real hybrid inverter behind a Modbus adapter: the Solar Power
    // endpoint owns child electrical-sensor endpoints for each PV string and a
    // child that also carries Power Source (0x0011) for the battery.
    endpoints: [
      { endpointId: 0,     label: 'Root Node',      included: false, deviceTypes: [0x0016],                 parts: [13481, 13482, 13483, 13484] },
      { endpointId: 13481, label: 'Solax Inverter', included: false, deviceTypes: [0x0017, 0x0011, 0x0510], parts: [13482, 13483, 13484] },
      { endpointId: 13482, label: 'PV String 1',    included: false, deviceTypes: [0x0510],                 parts: [] },
      { endpointId: 13483, label: 'PV String 2',    included: false, deviceTypes: [0x0510],                 parts: [] },
      { endpointId: 13484, label: 'Battery',        included: false, deviceTypes: [0x0510, 0x0011],         parts: [] },
    ],
    hasSubscription: true,
  },
  {
    nodeId: 20001,
    name: 'Garage Meter',
    vendorName: 'Shelly',
    productName: 'Pro 3EM',
    hasSubscription: true,
    endpoints: [
      { endpointId: 0, label: 'Root Node',   included: false, deviceTypes: [0x0016], parts: [1] },
      { endpointId: 1, label: 'Grid Meter',  included: true,  deviceTypes: [0x0512], parts: [2], hasDem: true },
      { endpointId: 2, label: 'Grid Sensor', included: false, deviceTypes: [0x0510], parts: [] },
    ],
  },
  {
    nodeId: 40001,
    vendorName: 'Matter Energy',
    productName: 'Energy Gateway',
    hasSubscription: true,
    endpoints: [
      { endpointId: 0, label: 'Root Node', included: false, deviceTypes: [0x0016], parts: [1] },
      { endpointId: 1, label: 'Energy Tariff', included: true, deviceTypes: [0x0513], parts: [] },
    ],
  },
  {
    // matter-esp32-appliance-bridge: bridged appliances with Operational State and
    // a Mode cluster, but no power measurement.
    nodeId: 50001,
    vendorName: 'Tomas McGuinness',
    productName: 'Appliance Bridge',
    hasSubscription: true,
    endpoints: [
      { endpointId: 0, label: 'Root Node',        included: false, deviceTypes: [0x0016],         parts: [1, 3, 4] },
      { endpointId: 1, label: 'Aggregator',       included: false, deviceTypes: [0x000e],         parts: [3, 4] },
      { endpointId: 3, label: 'Bosch Dishwasher', included: false, deviceTypes: [0x0013, 0x0075], parts: [] },
      { endpointId: 4, label: 'Samsung Washer',   included: false, deviceTypes: [0x0013, 0x0073], parts: [] },
    ],
  },
  {
    nodeId: 30001,
    vendorName: 'Cold Bear',
    productName: 'Smart Meter',
    hasSubscription: true,
    endpoints: [
      { endpointId: 0, label: 'Root Node',   included: false, deviceTypes: [0x0016], parts: [1,2] },
      { endpointId: 1, label: 'Meter Reference Point',  included: true,  deviceTypes: [0x0512], parts: [2] },
      { endpointId: 2, label: 'Electrical Sensor', included: false, deviceTypes: [0x0514], parts: [] },
    ],
  },
]

// The bridged dishwasher's live state: it cycles Stopped -> Running (with phases)
// -> Stopped every few minutes so the Appliances tab has something to follow.
const DISHWASHER_PHASES = ['Pre-wash', 'Main wash', 'Rinse', 'Drying']
function dishwasherCycle() {
  const t = Math.floor(Date.now() / 1000) % 240
  return t < 60 ? { state: 0, phase: null } : { state: 1, phase: Math.min(3, Math.floor((t - 60) / 45)) }
}
function dishwasherState() {
  const { state, phase } = dishwasherCycle()
  return {
    node_id: 50001, endpoint_id: 3, device_type: 0x0075, reachable: true,
    operational_state: state, program_id: 0, program: 'Eco 50°',
    phase: phase === null ? '' : DISHWASHER_PHASES[phase],
    countdown_s: state === 1 ? (240 - (Math.floor(Date.now() / 1000) % 240)) * 45 : null,
  }
}

function mockProfiles() {
  // Monday-first weekly pattern from [days with data, runs, Wh per run].
  const weekdays = (rows: [number, number][], whPerRun: number) =>
    rows.map(([days, runs]) => ({
      days,
      runs_per_day: days ? runs / days : 0,
      energy_wh_per_day: days ? (runs * whPerRun) / days : 0,
    }))
  // node_11 (Oven) and node_12 (Dishwasher, 7.5 W standby) have learned profiles;
  // node_13 (Kettle) idles at 0 W so its standby is 0 and is excluded from learning;
  // node_42 is still learning.
  return [
    {
      graph_id: 'node_11',
      trained: true,
      standby_w: 3,
      avg_program_power_w: 1820,
      std_program_power_w: 210,
      avg_program_len_min: 112,
      std_program_len_min: 9,
      program_count: 14,
      days_with_data: 26,
      trained_unix: Math.floor(Date.now() / 1000) - 3600,
      window_days: 30,
      // Mostly weekend cooking; no data at all for Tuesdays.
      weekdays: weekdays([[4, 1], [0, 0], [4, 1], [4, 0], [4, 3], [5, 4], [5, 5]], 3400),
    },
    {
      graph_id: 'node_12', trained: true, standby_w: 7.5, avg_program_power_w: 1150, std_program_power_w: 90, avg_program_len_min: 95, std_program_len_min: 12, program_count: 9, days_with_data: 26, trained_unix: Math.floor(Date.now() / 1000) - 3600, window_days: 30, weekdays: weekdays([[4, 2], [4, 0], [4, 2], [4, 0], [3, 1], [4, 2], [3, 2]], 1820),
      // Linked to the bridged dishwasher, so it is learned per program too.
      device: dishwasherState(),
      programs: [
        { id: 0, name: 'Eco 50°',   runs: 6, avg_program_power_w: 980,  std_program_power_w: 60, avg_program_len_min: 180, std_program_len_min: 6, energy_wh: 1450, weekday_runs: [2, 0, 1, 0, 1, 1, 1] },
        { id: 1, name: 'Quick 45°', runs: 3, avg_program_power_w: 1490, std_program_power_w: 80, avg_program_len_min: 35,  std_program_len_min: 3, energy_wh: 870,  weekday_runs: [0, 0, 1, 0, 0, 1, 1] },
      ],
    },
    { graph_id: 'node_13', excluded_from_learning: true, trained: true, standby_w: 0, avg_program_power_w: 2900, std_program_power_w: 60, avg_program_len_min: 4, std_program_len_min: 1, program_count: 40, days_with_data: 26, trained_unix: Math.floor(Date.now() / 1000) - 3600, window_days: 30, weekdays: weekdays([[4, 5], [4, 5], [4, 6], [4, 5], [3, 4], [4, 8], [3, 7]], 190) },
    {
      graph_id: 'node_42',
      trained: false,
    },
  ]
}

// First-run states for trying the configuration-driven tabs: load the app with
// ?mock=empty (nothing commissioned or wired) or ?mock=unwired (devices
// commissioned, nothing assigned yet). The seed above is used otherwise.
const mockSeed = new URLSearchParams(window.location.search).get('mock')
if (mockSeed === 'empty' || mockSeed === 'unwired') {
  nodeConfigs = nodeConfigs.filter(n => n.id === 'consumer_unit')
  edgeConfigs = []
  if (mockSeed === 'empty') devices = []
}

const powerWs = ws.link('ws://*/ws')

// --- OpenADR VEN mock --------------------------------------------------------
// A small stand-in for the firmware's state machine: enabling it walks through
// the states to RUNNING, and every change is pushed over the websocket as an
// `openadr_status` frame, like the device does.
const OPENADR_STARTUP = ['AUTHENTICATING', 'REGISTERING_VEN', 'CONNECTING_MQTT', 'DISCOVERING', 'RUNNING']

let openAdrConfig: OpenAdrConfig = {
  enabled: true,
  vtn_base_url: 'http://192.168.1.10:5000',
  client_id: 'hems-demo-1',
  secret_set: true,
  ven_name: 'hems-a1b2c3',
  forecast_source: 'net',
  mqtt_host_override: '',
}

const openAdrIdle: OpenAdrStatus = {
  state: 'DISABLED',
  last_error: '',
  ven_id: '',
  program_id: '',
  program_name: '',
  event_id: '',
  event_found: false,
  mqtt_connected: false,
  last_report_ts: 0,
  last_report_http: 0,
  next_report_ts: 0,
  retry_ts: 0,
  forecast_source_used: '',
  activity: [],
}
let openAdrStatus: OpenAdrStatus = { ...openAdrIdle }
let openAdrTimer: ReturnType<typeof setTimeout> | null = null
const openAdrClients = new Set<{ send: (data: string) => void }>()

const nowSec = () => Math.floor(Date.now() / 1000)

function openAdrPush() {
  const frame = JSON.stringify({ type: 'openadr_status', data: openAdrStatus })
  openAdrClients.forEach(c => c.send(frame))
}

function openAdrLog(kind: string, text: string) {
  openAdrStatus = { ...openAdrStatus, activity: [{ ts: nowSec(), kind, text }, ...openAdrStatus.activity].slice(0, 20) }
  openAdrPush()
}

function openAdrSendForecast() {
  const used = openAdrConfig.forecast_source
  openAdrStatus = { ...openAdrStatus, last_report_ts: nowSec(), last_report_http: 201, forecast_source_used: used }
  openAdrLog('report', `Forecast, 24 intervals, ${used}: HTTP 201`)
}

function openAdrRestart(keepIds: boolean) {
  if (openAdrTimer) clearTimeout(openAdrTimer)
  openAdrStatus = {
    ...openAdrIdle,
    activity: openAdrStatus.activity,
    ven_id: keepIds ? openAdrStatus.ven_id : '',
    program_id: keepIds ? openAdrStatus.program_id : '',
    event_id: keepIds ? openAdrStatus.event_id : '',
    event_found: keepIds && openAdrStatus.event_found,
  }
  if (!openAdrConfig.enabled) {
    openAdrLog('state', 'DISABLED')
    return
  }

  let step = 0
  const advance = () => {
    const state = OPENADR_STARTUP[step++]
    openAdrStatus = { ...openAdrStatus, state }
    if (state === 'CONNECTING_MQTT') openAdrStatus.ven_id = 'ven-a7d498e6ae4a4de6'
    if (state === 'DISCOVERING') openAdrStatus.mqtt_connected = true
    if (state === 'RUNNING') {
      const nextHour = Math.floor(nowSec() / 3600) * 3600 + 3600
      openAdrStatus = {
        ...openAdrStatus,
        program_id: 'program-c9499a63b2d24295',
        program_name: 'HomeForecast',
        event_id: 'event-368de20708534772',
        event_found: true,
        next_report_ts: nextHour + 5,
      }
    }
    openAdrLog('state', state)
    if (state === 'RUNNING') openAdrSendForecast()
    else openAdrTimer = setTimeout(advance, 700)
  }
  advance()
}
openAdrRestart(false)

export const handlers = [
  http.get('/api/openadr/config', () => {
    return HttpResponse.json(openAdrConfig)
  }),

  http.put('/api/openadr/config', async ({ request }) => {
    const { client_secret, ...fields } = (await request.json()) as Partial<OpenAdrConfig> & { client_secret?: string }
    if (fields.vtn_base_url && !fields.vtn_base_url.startsWith('http://')) {
      return new HttpResponse('Invalid config', { status: 400 })
    }
    // An empty secret keeps the stored one; the secret itself is never returned.
    openAdrConfig = { ...openAdrConfig, ...fields, secret_set: openAdrConfig.secret_set || !!client_secret }
    if (!openAdrConfig.ven_name) openAdrConfig.ven_name = 'hems-a1b2c3'
    openAdrRestart(true)
    return HttpResponse.json(openAdrConfig)
  }),

  http.get('/api/openadr/status', () => {
    return HttpResponse.json(openAdrStatus)
  }),

  http.post('/api/openadr/send-now', () => {
    if (openAdrStatus.state === 'RUNNING') openAdrSendForecast()
    else openAdrLog('info', 'Forecast will be sent once the VEN is running')
    return HttpResponse.json({}, { status: 202 })
  }),

  http.post('/api/openadr/reset', () => {
    openAdrLog('info', 'Registration reset, cached IDs cleared')
    openAdrRestart(false)
    return HttpResponse.json({}, { status: 202 })
  }),

  http.get('/api/settings', () => {
    return HttpResponse.json(settings)
  }),

  http.put('/api/settings', async ({ request }) => {
    const body = (await request.json()) as Settings
    settings = { ...settings, ...body }
    return HttpResponse.json(settings)
  }),

  http.get('/api/devices', () => {
    return HttpResponse.json({ devices })
  }),

  http.get('/api/devices/simple', () => {
    const ELECTRICAL_SENSOR_DT = 0x0510
    const SOLAR_POWER_DT = 0x0017
    const simpleDevices = devices.flatMap(d => {
      const ep0 = d.endpoints.find(e => e.endpointId === 0)
      const ep0Parts = ep0?.parts ?? []
      const candidates = ep0Parts.length > 0
        ? d.endpoints.filter(e => ep0Parts.includes(e.endpointId))
        : d.endpoints.filter(e => e.endpointId !== 0)
      // DEM is node-level: true if any endpoint on the device carries the flag.
      const hasDem = d.endpoints.some(e => e.hasDem)
      return candidates.map(ep => {
        const partEps = (ep.parts ?? []).map(id => d.endpoints.find(e => e.endpointId === id)).filter(Boolean)
        const hasElectricalSensor = [ep, ...partEps].some(e => e?.deviceTypes?.includes(ELECTRICAL_SENSOR_DT))
        const hasSolarPower = [ep, ...partEps].some(e => e?.deviceTypes?.includes(SOLAR_POWER_DT))
        return { nodeId: d.nodeId, endpointId: ep.endpointId, label: ep.label || `EP${ep.endpointId}`, hasElectricalSensor, hasSolarPower, hasDem }
      })
    })
    return HttpResponse.json({ devices: simpleDevices })
  }),

  http.get('/api/devices/endpoints', ({ request }) => {
    const url = new URL(request.url)
    const filterTypes = (url.searchParams.get('deviceTypeId') ?? '0').split(',')
      .map(raw => raw.startsWith('0x') ? parseInt(raw, 16) : parseInt(raw, 10))
    // An endpoint may be assigned to at most one topology node regardless of role,
    // so exclude any node that has already claimed a nodeId/endpointId. Linked
    // appliance devices (settings.device) are a separate claim, used with role=device.
    const deviceRole = url.searchParams.get('role') === 'device'
    const claim = (n: NodeConfig) => (deviceRole ? n.settings?.device : n.settings) as Record<string, unknown> | undefined
    const inUse = nodeConfigs
      .map(claim)
      .filter(c => typeof c?.nodeId === 'number' && typeof c?.endpointId === 'number')
      .map(c => ({ nodeId: c!.nodeId as number, endpointId: c!.endpointId as number }))
    const endpoints = devices.flatMap(d =>
      d.endpoints
        .filter(ep => ep.endpointId !== 0 && ep.deviceTypes?.some(t => filterTypes.includes(t)))
        .filter(ep => !inUse.some(u => u.nodeId === d.nodeId && u.endpointId === ep.endpointId))
        .map(ep => ({
          nodeId: d.nodeId, endpointId: ep.endpointId, label: ep.label || `EP${ep.endpointId}`, deviceName: d.productName,
          deviceType: ep.deviceTypes!.find(t => filterTypes.includes(t)),
        }))
    )
    return HttpResponse.json({ endpoints })
  }),

  http.put('/api/devices/:nodeId/name', async ({ params, request }) => {
    const nodeId = Number(params.nodeId)
    const body = (await request.json()) as { name: string }
    devices = devices.map((d) => (d.nodeId === nodeId ? { ...d, name: body.name } : d))
    return HttpResponse.json({})
  }),

  http.put('/api/devices/:nodeId/endpoints/:endpointId', async ({ params, request }) => {
    const nodeId = Number(params.nodeId)
    const endpointId = Number(params.endpointId)
    const body = (await request.json()) as { included: boolean }
    devices = devices.map((d) =>
      d.nodeId === nodeId
        ? {
            ...d,
            endpoints: d.endpoints.map((ep) =>
              ep.endpointId === endpointId ? { ...ep, included: body.included } : ep
            ),
          }
        : d
    )
    return HttpResponse.json({})
  }),

  http.get('/api/nodes', () => {
    // Mirror the firmware: nodes wired to a Matter endpoint carry the current
    // cached ElectricalPowerMeasurement values (cluster 144) so power renders on load.
    const nodes = nodeConfigs.map(n => {
      const nodeId = n.settings?.nodeId
      const endpointId = n.settings?.endpointId
      if (typeof nodeId !== 'number' || typeof endpointId !== 'number') return n
      // PV strings export DC power; the battery follows Matter (negative = discharging).
      const type = n.settings?.type
      const activePower =
        type === 'pvString' ? 1800000 :
        type === 'battery'  ? -2500000 :
        type === 'solarInverter' ? -3000000 : // generating
        mockPowerMw[n.id] ?? 1000000
      return {
        ...n,
        values: [
          { clusterId: 144, attributeId: 0x04, value: 230000 },     // 230.0 V
          { clusterId: 144, attributeId: 0x05, value: 4350 },       // 4.35 A
          { clusterId: 144, attributeId: 0x08, value: activePower },
          // Battery state of charge: Power Source BatPercentRemaining, half-percent units.
          ...(type === 'battery' ? [{ clusterId: 0x2f, attributeId: 0x0c, value: 156 }] : []), // 78%
        ],
      }
    })
    return HttpResponse.json({ nodes, edges: edgeConfigs })
  }),

  http.put('/api/nodes/:nodeId', async ({ params, request }) => {
    const id = params.nodeId as string
    const body = (await request.json()) as { x: number; y: number; settings?: Record<string, unknown> }
    const existing = nodeConfigs.find(n => n.id === id)
    if (existing) {
      existing.x = body.x
      existing.y = body.y
      if (body.settings) existing.settings = body.settings
    } else {
      nodeConfigs.push({ id, x: body.x, y: body.y, settings: body.settings ?? {} })
    }
    return HttpResponse.json({})
  }),

  http.get('/api/data/grid', ({ request }) => {
    const url = new URL(request.url)
    const date = url.searchParams.get('date') ?? new Date().toISOString().slice(0, 10)
    const [year, month, day] = date.split('-').map(Number)
    const startOfDay = Math.floor(new Date(year, month - 1, day).getTime() / 1000)
    const endOfDay = startOfDay + 86400
    const nowSec = Math.floor(Date.now() / 1000)
    const endTime = Math.min(nowSec, endOfDay)
    const records = []
    for (let t = startOfDay; t < endTime; t += 60) {
      const hour = (t - startOfDay) / 3600
      const base = 400
      const morning = hour >= 7 && hour < 9 ? 1800 * Math.sin(Math.PI * (hour - 7) / 2) : 0
      const evening = hour >= 17 && hour < 21 ? 2500 * Math.sin(Math.PI * (hour - 17) / 4) : 0
      const solar = hour >= 9 && hour < 17 ? 3000 * Math.sin(Math.PI * (hour - 9) / 8) : 0
      const noise = (Math.random() - 0.5) * 150
      // positive = import, negative = export
      records.push({ minute: t, power_w: Math.round(base + morning + evening - solar + noise) })
    }
    return HttpResponse.json({ records })
  }),

  http.get('/api/data/node', ({ request }) => {
    const url = new URL(request.url)
    const id = url.searchParams.get('id') ?? ''

    // ?days=N: the hourly heatmap, oldest day first. Grid imports morning and
    // evening and exports around midday; the oven runs in its usual bursts with
    // more cooking at weekends; any other stream idles at a small baseload.
    const heatDays = url.searchParams.get('days')
    if (heatDays) {
      const n = Math.min(60, Math.max(1, Number(heatDays) || 14))
      const isGrid = edgeConfigs.some(e => e.target === 'consumer_unit' && e.targetHandle === 'grid' && e.source === id)
      const now = new Date()
      const days = []
      for (let back = n - 1; back >= 0; back--) {
        const d = new Date(now.getFullYear(), now.getMonth(), now.getDate() - back)
        const date = `${d.getFullYear()}-${String(d.getMonth() + 1).padStart(2, '0')}-${String(d.getDate()).padStart(2, '0')}`
        const weekend = d.getDay() === 0 || d.getDay() === 6
        const lastHour = back === 0 ? now.getHours() : 23
        const wh: (number | null)[] = []
        const peak: (number | null)[] = []
        for (let h = 0; h < 24; h++) {
          const jitter = Math.abs(Math.sin((d.getDate() * 31 + h) * 12.9898)) // stable per (day, hour)
          let v: number
          let p: number
          if (h > lastHour || (back === 9 && h >= 3 && h < 6)) { wh.push(null); peak.push(null); continue }
          if (isGrid) {
            const morning = h >= 7 && h < 9 ? 1200 : 0
            const evening = h >= 17 && h < 21 ? 1800 : 0
            const solar = h >= 9 && h < 17 ? 2600 * Math.sin(Math.PI * (h - 9 + 0.5) / 8) * (0.4 + jitter * 0.6) : 0
            v = 350 + morning + evening - solar + jitter * 150
            p = v + (v > 0 ? 1 : -1) * 900 * jitter
          } else if (id === 'node_11') {
            const cooking = (h === 11 && weekend) || (h === 18 && jitter > 0.25) || (h === 12 && weekend && jitter > 0.5)
            v = cooking ? 900 + jitter * 900 : 0
            p = cooking ? 2050 : 0
          } else {
            v = 40 + jitter * 30
            p = v + 60
          }
          wh.push(Math.round(v * 10) / 10)
          peak.push(Math.round(p * 10) / 10)
        }
        days.push({ date, wh, peak_w: peak })
      }
      return HttpResponse.json({ id, role: isGrid ? 'grid' : 'load', days })
    }

    const date = url.searchParams.get('date') ?? new Date().toISOString().slice(0, 10)
    const [year, month, day] = date.split('-').map(Number)
    const startOfDay = Math.floor(new Date(year, month - 1, day).getTime() / 1000)
    const endOfDay = startOfDay + 86400
    const nowSec = Math.floor(Date.now() / 1000)
    const endTime = Math.min(nowSec, endOfDay)

    // Only the seeded oven has synthetic data; other nodes return empty (the
    // chart then shows "No recordings for this day").
    if (id !== 'node_11') return HttpResponse.json({ records: [] })

    // An oven runs in a few short bursts: ~2kW with the element duty-cycling.
    const bursts = [[11.0, 11.8], [18.0, 19.25]] // [startHour, endHour]
    const records = []
    for (let t = startOfDay; t < endTime; t += 60) {
      const hour = (t - startOfDay) / 3600
      const inBurst = bursts.some(([a, b]) => hour >= a && hour < b)
      const duty = inBurst && (Math.floor((t - startOfDay) / 60) % 5) < 3 // ~60% on
      const noise = duty ? (Math.random() - 0.5) * 120 : 0
      records.push({ minute: t, power_w: Math.round((duty ? 2000 : 0) + noise) })
    }
    return HttpResponse.json({ records })
  }),

  http.get('/api/data/daily-energy', ({ request }) => {
    const url = new URL(request.url)
    const days = Math.min(60, Math.max(1, Number(url.searchParams.get('days') ?? 30) || 30))

    // Mirror the firmware: every node wired to the consumer unit is a stream,
    // its role taken from the CU handle it connects to.
    const streams: { id: string; role: 'grid' | 'solar' | 'load' }[] = []
    for (const e of edgeConfigs) {
      let id: string | null = null
      let handle: string | undefined
      if (e.source === 'consumer_unit') { id = e.target; handle = e.sourceHandle }
      else if (e.target === 'consumer_unit') { id = e.source; handle = e.targetHandle }
      if (!id || streams.some(s => s.id === id)) continue
      if (handle === 'tariff') continue // prices power, meters none
      const role = handle === 'grid' ? 'grid' : handle?.startsWith('solar') ? 'solar' : 'load'
      streams.push({ id, role })
    }

    // Deterministic per-(node, day) noise so the chart is stable across reloads.
    const rand = (seed: string) => {
      let h = 2166136261
      for (const c of seed) h = Math.imul(h ^ c.charCodeAt(0), 16777619)
      return ((h >>> 0) % 1000) / 1000
    }

    const today = new Date()
    const result = []
    for (let back = days - 1; back >= 0; back--) {
      const d = new Date(today.getFullYear(), today.getMonth(), today.getDate() - back)
      const date = `${d.getFullYear()}-${String(d.getMonth() + 1).padStart(2, '0')}-${String(d.getDate()).padStart(2, '0')}`
      // A couple of missing days to exercise the no-data rendering.
      if (back === 12 || back === 13) { result.push({ date, kwh: {} }); continue }

      const kwh: Record<string, number> = {}
      let loads = 0
      for (const s of streams.filter(s => s.role === 'load')) {
        const v = +(0.5 + rand(`${s.id}-${date}`) * 3).toFixed(3)
        kwh[s.id] = v
        loads += v
      }
      const total = loads + 4 + rand(`base-${date}`) * 3
      const solar = streams.some(s => s.role === 'solar') ? rand(`sun-${date}`) * 10 : 0
      for (const s of streams) {
        if (s.role === 'solar') kwh[s.id] = -solar.toFixed(3) // raw Matter sign: generating is negative
        if (s.role === 'grid') kwh[s.id] = +(total - solar).toFixed(3)
      }

      // Solar vs grid split per load. Mirrors the firmware's shape; the mock
      // topology has no solar meter, so a varying self-powered share stands in
      // for one, scaled per device so the column shows a spread.
      const selfFrac = solar > 0 ? Math.min(1, solar / total) : rand(`sun-${date}`) * 0.6
      const solar_kwh: Record<string, number> = {}
      const grid_kwh: Record<string, number> = {}
      const splitInto = (id: string, v: number) => {
        const f = Math.min(1, selfFrac * (0.5 + rand(`self-${id}`)))
        solar_kwh[id] = +(v * f).toFixed(3)
        grid_kwh[id] = +(v * (1 - f)).toFixed(3)
      }
      for (const s of streams.filter(s => s.role === 'load')) splitInto(s.id, kwh[s.id])
      splitInto('__unmonitored', total - loads)

      // Cost mirrors the firmware: only grid import is paid for, shared across
      // consumers by their share of consumption, at a blended ~£0.22/kWh.
      if (back < TARIFF_DAYS_OF_HISTORY && nodeConfigs.some(n => n.id === 'tariff')) {
        const importCost = Math.max(0, total - solar) * 0.22
        const cost: Record<string, number> = {}
        for (const s of streams.filter(s => s.role === 'load')) cost[s.id] = +(importCost * kwh[s.id] / total).toFixed(4)
        cost.__unmonitored = +(importCost * (total - loads) / total).toFixed(4)
        result.push({ date, kwh, cost, solar_kwh, grid_kwh })
      } else {
        result.push({ date, kwh, solar_kwh, grid_kwh })
      }
    }
    const currency = nodeConfigs.some(n => n.id === 'tariff') ? { currency: 826 } : {}
    return HttpResponse.json({ nodes: streams, days: result, ...currency })
  }),

  // Live cost, priced like the daily cost: import x current slot price, shared
  // across the loads by their share of consumption.
  http.get('/api/cost/now', () => {
    const loadIds = edgeConfigs
      .filter(e => e.source === 'consumer_unit' && e.sourceHandle !== 'tariff')
      .map(e => e.target)
    const loads = nodeConfigs
      .filter(n => loadIds.includes(n.id) && n.settings.type === 'appliance')
      .map((n, i) => ({ id: n.id, name: (n.settings.name ?? n.settings.label ?? n.id) as string, power_w: [1850, 12, 0, 640][i % 4] }))
    const loadsSum = loads.reduce((a, l) => a + l.power_w, 0)
    const consumption = loadsSum + 420
    const solar = 900, battery = 300
    const importW = Math.max(0, consumption - solar - battery)
    const now = new Date()
    const priced = nodeConfigs.some(n => n.id === 'tariff')
    const price = mockTariffPrice(Math.floor((now.getHours() * 60 + now.getMinutes()) / 15)) / 1e5
    // The battery holds mostly off-peak charge (7.5p/kWh, grossed up for losses), 40% solar.
    const batteryPrice = 0.075 / 0.9 * 0.6
    const rate = importW / 1000 * price + battery / 1000 * batteryPrice
    const share = (w: number) => (priced ? { cost_per_hour: rate * w / consumption } : {})
    return HttpResponse.json({
      available: true, complete: true, priced,
      ...(priced ? {
        currency: 826, price, cost_per_hour: rate, effective_price: rate / (consumption / 1000),
        battery_price: batteryPrice, battery_charge_cost_per_hour: 0,
      } : {}),
      consumption_w: consumption, import_w: importW, export_w: 0,
      sources_w: { grid: importW, solar, battery },
      loads: loads.map(l => ({ ...l, ...share(l.power_w) })),
      unmonitored: { power_w: consumption - loadsSum, ...share(consumption - loadsSum) },
    })
  }),

  // Today's use and cost per 15-minute slot, from a simulated battery. It charges
  // off-peak overnight, then covers the house at what that charge cost (solar
  // helps at midday, free) until it is empty, after which the house pays the tariff.
  http.get('/api/cost/slots', () => {
    const priced = nodeConfigs.some(n => n.id === 'tariff')
    const now = new Date()
    const nowSlot = Math.floor((now.getHours() * 60 + now.getMinutes()) / 15)
    const ROUND_TRIP = 0.9
    const CHARGE_KW = 3
    let held = 0      // kWh the battery can deliver
    let heldCost = 0  // what that energy cost
    const slots = Array.from({ length: 96 }, (_, i) => {
      // PV: a bell from 07:00 to 17:00 peaking at 3.2 kW (0.8 kWh a slot).
      const pv = i >= 28 && i < 68 ? 0.8 * Math.sin(((i - 28) / 40) * Math.PI) : 0
      if (i > nowSlot) return { kwh: 0, cost: 0, solar_kwh: 0, soc: undefined }
      const kwh = 0.2 + 0.1 * Math.sin(i / 7) ** 2
      const tariff = mockTariffPrice(i) / 1e5
      const offPeak = i >= 2 && i < 22 // 00:30-05:30
      if (offPeak) {
        // Charge at the off-peak rate; the house runs from the grid meanwhile.
        const inKwh = Math.min(CHARGE_KW / 4, (9 - held) / ROUND_TRIP)
        held += inKwh * ROUND_TRIP
        heldCost += inKwh * tariff
        return { kwh, cost: kwh * tariff, solar_kwh: pv, soc: 10 + (held / 9) * 90 }
      }
      const solar = i >= 36 && i < 60 ? kwh * 0.4 : 0 // 09:00-15:00, free
      const fromBattery = Math.min(kwh - solar, held)
      const batteryPrice = held > 0 ? heldCost / held : 0
      held -= fromBattery
      heldCost -= fromBattery * batteryPrice
      const fromGrid = kwh - solar - fromBattery
      return { kwh, cost: fromBattery * batteryPrice + fromGrid * tariff, solar_kwh: pv, soc: 10 + (held / 9) * 90 }
    })
    return HttpResponse.json({
      date: now.toISOString().slice(0, 10), building: false, priced,
      ...(priced ? { currency: 826 } : {}),
      slots: slots.map(s => ({
        kwh: +s.kwh.toFixed(4),
        ...(priced ? { cost: +s.cost.toFixed(5) } : {}),
        solar_kwh: +s.solar_kwh.toFixed(4),
        ...(s.soc !== undefined ? { soc_pct: Math.round(s.soc * 2) / 2 } : {}),
      })),
    })
  }),

  // Origin of the energy held in the battery, from the firmware's ledger.
  http.get('/api/battery/source', () => {
    return HttpResponse.json({ known: true, solar_pct: 62, grid_pct: 38 })
  }),

  http.get('/api/tariff', ({ request }) => {
    const url = new URL(request.url)
    const date = url.searchParams.get('date') ?? new Date().toISOString().slice(0, 10)
    const assigned = nodeConfigs.some(n => n.id === 'tariff')
    const [y, m, d] = date.split('-').map(Number)
    const today = new Date()
    const daysAgo = Math.round((new Date(today.getFullYear(), today.getMonth(), today.getDate()).getTime() - new Date(y, m - 1, d).getTime()) / 86400000)
    // Prices exist from the day the tariff was assigned up to tomorrow.
    const priced = assigned && daysAgo < TARIFF_DAYS_OF_HISTORY && daysAgo >= -1
    return HttpResponse.json({
      date,
      assigned,
      ...(assigned ? { provider: 'Mock Energy', label: 'Time of Use' } : {}),
      ...(priced ? { currency: 826, decimals: 5, unit: 0 } : {}),
      slots: priced ? Array.from({ length: 96 }, (_, i) => mockTariffPrice(i)) : [],
    })
  }),

  http.put('/api/topology/tariff', async ({ request }) => {
    const body = (await request.json()) as { nodeId: number; endpointId: number; label: string }
    const cu = nodeConfigs.find(n => n.id === 'consumer_unit')
    const x = (cu?.x ?? 0) - 220
    const y = (cu?.y ?? 0) + 120
    const settings = { label: body.label, type: 'tariff', nodeId: body.nodeId, endpointId: body.endpointId }
    const edge = { id: 'tariff-tariff-out-consumer_unit-tariff', source: 'tariff', sourceHandle: 'tariff-out', target: 'consumer_unit', targetHandle: 'tariff' }
    nodeConfigs = [...nodeConfigs.filter(n => n.id !== 'tariff'), { id: 'tariff', x, y, settings }]
    edgeConfigs = [...edgeConfigs.filter(e => e.id !== edge.id), edge]
    return HttpResponse.json({ node: { id: 'tariff', x, y, settings }, edge })
  }),

  http.put('/api/topology/grid', async ({ request }) => {
    const body = (await request.json()) as { nodeId: number; endpointId: number; label: string }
    const cu = nodeConfigs.find(n => n.id === 'consumer_unit')
    const cuX = cu?.x ?? 0
    const cuY = cu?.y ?? 0
    const nodeX = cuX - 220
    const nodeY = cuY
    const nodeId = 'grid_meter'
    const edgeId = 'grid_meter-power-out-consumer_unit-grid'
    const settings = { label: body.label, type: 'device', nodeId: body.nodeId, endpointId: body.endpointId }
    const existing = nodeConfigs.find(n => n.id === nodeId)
    if (existing) {
      existing.x = nodeX; existing.y = nodeY; existing.settings = settings
    } else {
      nodeConfigs.push({ id: nodeId, x: nodeX, y: nodeY, settings })
    }
    if (!edgeConfigs.some(e => e.id === edgeId)) {
      edgeConfigs.push({ id: edgeId, source: nodeId, sourceHandle: 'power-out', target: 'consumer_unit', targetHandle: 'grid' })
    }
    return HttpResponse.json({
      node: { id: nodeId, x: nodeX, y: nodeY, settings },
      edge: { id: edgeId, source: nodeId, sourceHandle: 'power-out', target: 'consumer_unit', targetHandle: 'grid' },
    })
  }),

  http.put('/api/topology/solar', async ({ request }) => {
    const body = (await request.json()) as { nodeId: number; endpointId: number; label: string }
    const cu = nodeConfigs.find(n => n.id === 'consumer_unit')
    const cuX = cu?.x ?? 0
    const cuY = cu?.y ?? 0
    const nodeX = cuX + 220
    const nodeY = cuY
    const nodeId = 'solar_inverter'
    const edgeId = 'solar_inverter-power-out-consumer_unit-solar_input'
    const settings = { label: body.label, type: 'solarInverter', nodeId: body.nodeId, endpointId: body.endpointId }

    const upsertNode = (id: string, x: number, y: number, s: Record<string, unknown>) => {
      const e = nodeConfigs.find(n => n.id === id)
      if (e) { e.x = x; e.y = y; e.settings = s } else { nodeConfigs.push({ id, x, y, settings: s }) }
    }
    const upsertEdge = (e: EdgeConfig) => {
      if (!edgeConfigs.find(x => x.id === e.id)) edgeConfigs.push(e)
    }

    upsertNode(nodeId, nodeX, nodeY, settings)
    upsertEdge({ id: edgeId, source: nodeId, sourceHandle: 'power-out', target: 'consumer_unit', targetHandle: 'solar_input' })

    // Mirror the firmware: surface the inverter's child PV-string / battery endpoints
    // as their own nodes wired to the inverter. Battery = child carrying Power Source.
    const POWER_SOURCE_DT = 0x0011
    const dev = devices.find(d => d.nodeId === body.nodeId)
    const solarEp = dev?.endpoints.find(e => e.endpointId === body.endpointId)
    let pvIndex = 0
    for (const childId of solarEp?.parts ?? []) {
      const child = dev?.endpoints.find(e => e.endpointId === childId)
      if (!child) continue
      const isBattery = child.deviceTypes?.includes(POWER_SOURCE_DT)
      const isSensor = child.deviceTypes?.includes(0x0510)
      if (!isBattery && !isSensor) continue
      if (isBattery) {
        const id = `battery_${childId}`
        upsertNode(id, nodeX, nodeY + 160, { label: 'Battery', type: 'battery', nodeId: body.nodeId, endpointId: childId })
        upsertEdge({ id: `solar_inverter-battery-${id}-power-in`, source: nodeId, sourceHandle: 'battery', target: id, targetHandle: 'power-in' })
      } else {
        const id = `pv_string_${childId}`
        upsertNode(id, nodeX + 220, nodeY - 60 + pvIndex * 90, { label: `PV String ${pvIndex + 1}`, type: 'pvString', nodeId: body.nodeId, endpointId: childId })
        upsertEdge({ id: `${id}-power-out-solar_inverter-dc_in`, source: id, sourceHandle: 'power-out', target: nodeId, targetHandle: 'dc_in' })
        pvIndex++
      }
    }

    return HttpResponse.json({
      node: { id: nodeId, x: nodeX, y: nodeY, settings },
      edge: { id: edgeId, source: nodeId, sourceHandle: 'power-out', target: 'consumer_unit', targetHandle: 'solar_input' },
    })
  }),

  http.delete('/api/nodes/:nodeId', ({ params }) => {
    const id = params.nodeId as string
    nodeConfigs = nodeConfigs.filter(n => n.id !== id)
    edgeConfigs = edgeConfigs.filter(e => e.source !== id && e.target !== id)
    return HttpResponse.json({})
  }),

  http.post('/api/edges', async ({ request }) => {
    const body = (await request.json()) as EdgeConfig
    const existing = edgeConfigs.find(e => e.id === body.id)
    if (!existing) edgeConfigs.push(body)
    return HttpResponse.json({})
  }),

  http.delete('/api/edges/:edgeId', ({ params }) => {
    const id = params.edgeId as string
    edgeConfigs = edgeConfigs.filter(e => e.id !== id)
    return HttpResponse.json({})
  }),

  http.delete('/api/edges/:edgeId', () => {
    return HttpResponse.json({})
  }),

  http.put('/api/nodes/:nodeId/settings', async ({ params, request }) => {
    const id = params.nodeId as string
    const body = (await request.json()) as Record<string, unknown>
    const existing = nodeConfigs.find(n => n.id === id)
    if (existing) {
      existing.settings = { ...existing.settings, ...body }
    } else {
      nodeConfigs.push({ id, x: 0, y: 0, settings: body })
    }
    return HttpResponse.json({})
  }),

  http.get('/api/forecast/surplus', ({ request }) => {
    const url = new URL(request.url)
    const date = url.searchParams.get('date') ?? new Date(Date.now() + 86400000).toISOString().slice(0, 10)
    const [y, mo, d] = date.split('-').map(Number)
    const slots = Array.from({ length: 24 }, (_, h) => {
      const solar       = h >= 9  && h < 17 ? 3000 * Math.sin(Math.PI * (h - 9)  / 8) : 0
      const consumption = 400
        + (h >= 7  && h < 9  ? 1800 * Math.sin(Math.PI * (h - 7)  / 2) : 0)
        + (h >= 17 && h < 21 ? 2500 * Math.sin(Math.PI * (h - 17) / 4) : 0)
      const hour_ts = Math.floor(new Date(y, mo - 1, d, h).getTime() / 1000)
      return { hour_ts, surplus_w: Math.round(solar - consumption) }
    })
    return HttpResponse.json({ date, slots })
  }),

  http.get('/api/forecast/usage', ({ request }) => {
    const url = new URL(request.url)
    const date = url.searchParams.get('date') ?? new Date().toISOString().slice(0, 10)
    const hours = Array.from({ length: 24 }, (_, h) => h)
    const bump = (h: number, from: number, to: number, peak: number) =>
      h >= from && h < to ? Math.round(peak * Math.sin(Math.PI * (h - from + 0.5) / (to - from))) : 0
    const appliances = [
      { graph_id: 'node_11', name: 'Oven', power_w: hours.map(h => 3 + bump(h, 17, 20, 1400)) },
      { graph_id: 'node_12', name: 'Dishwasher', power_w: hours.map(h => 8 + bump(h, 20, 22, 900)) },
      { graph_id: 'node_13', name: 'Kettle', power_w: hours.map(h => bump(h, 7, 9, 350) + bump(h, 15, 17, 200)) },
    ]
    const other_w = hours.map(h => 280 + bump(h, 6, 10, 500) + bump(h, 16, 23, 700))
    // Fixed overnight charge window.
    const battery_charge_w = hours.map(h => (h >= 2 && h < 5 ? 2600 : 0))
    // What OpenADR reports: usage and charging net of solar, so it goes negative around midday.
    const demand_w = hours.map(h =>
      other_w[h] + battery_charge_w[h] + appliances.reduce((sum, a) => sum + a.power_w[h], 0) - bump(h, 8, 17, 3000))
    return HttpResponse.json({
      date, method: 'same-weekday', days_used: 4, appliances, other_w,
      battery_days_used: 7, battery_charge_w,
      vtn: { enabled: true, source: 'net', demand_w },
    })
  }),

  http.get('/api/forecast/consumption', ({ request }) => {
    const url = new URL(request.url)
    const date = url.searchParams.get('date') ?? new Date(Date.now() + 86400000).toISOString().slice(0, 10)
    const [y, mo, d] = date.split('-').map(Number)
    const slots = Array.from({ length: 24 }, (_, h) => {
      const base    = 400
      const morning = h >= 7  && h < 9  ? 1800 * Math.sin(Math.PI * (h - 7)  / 2) : 0
      const evening = h >= 17 && h < 21 ? 2500 * Math.sin(Math.PI * (h - 17) / 4) : 0
      const solar   = h >= 9  && h < 17 ? 3000 * Math.sin(Math.PI * (h - 9)  / 8) : 0
      const hour_ts = Math.floor(new Date(y, mo - 1, d, h).getTime() / 1000)
      return { hour_ts, power_w: Math.round(base + morning + evening - solar) }
    })
    return HttpResponse.json({ date, slots })
  }),

  http.post('/api/test/generate-sample-data', () => {
    return HttpResponse.json({})
  }),

  http.post('/api/test/rollup-hourly', () => {
    return HttpResponse.json({})
  }),

  http.post('/api/test/consumption-forecast/compute', () => {
    return HttpResponse.json({})
  }),

  http.post('/api/test/run-daily-job', () => {
    return HttpResponse.json({})
  }),

  http.get('/api/appliance/profiles', () => {
    return HttpResponse.json({ appliances: mockProfiles() })
  }),

  http.get('/api/appliance/profile', ({ request }) => {
    const id = new URL(request.url).searchParams.get('id')
    return HttpResponse.json(mockProfiles().find(p => p.graph_id === id) ?? { graph_id: id, trained: false })
  }),

  http.post('/api/test/appliance-profiles/train', () => {
    return HttpResponse.json({ trained: true })
  }),

  http.get('/api/forecast/solar', ({ request }) => {
    const url = new URL(request.url)
    const date = url.searchParams.get('date') ?? new Date().toISOString().slice(0, 10)
    const [y, mo, d] = date.split('-').map(Number)
    const slots = Array.from({ length: 24 }, (_, h) => {
      const x = (h - 13) / 4
      const power_w = h >= 6 && h <= 20 ? Math.round(3500 * Math.exp(-x * x)) : 0
      const hour_ts = Math.floor(new Date(y, mo - 1, d, h).getTime() / 1000)
      return { hour_ts, power_w }
    })
    return HttpResponse.json({ date, slots })
  }),

  http.post('/api/forecast/solar/fetch', () => {
    const today = new Date().toISOString().slice(0, 10)
    const estimates = []
    for (let h = 6; h <= 20; h++) {
      // Bell curve centred at solar noon (13:00), peak ~3500 W
      const x = (h - 13) / 4
      const watts = Math.max(0, Math.round(3500 * Math.exp(-x * x) + (Math.random() - 0.5) * 80))
      estimates.push({ time: `${String(h).padStart(2, '0')}:00`, watts })
    }
    const total_wh = estimates.reduce((s, e) => s + e.watts, 0)
    return HttpResponse.json({ date: today, estimates, total_wh })
  }),

  powerWs.addEventListener('connection', ({ client }) => {
    console.log('Connected!');
    openAdrClients.add(client)

    // Push ElectricalPowerMeasurement ActivePower (cluster 144, attr 0x08) updates
    // in the firmware's `attribute_batch` shape — one coalesced frame per tick — so
    // node power + edge flow animate. The battery value sweeps through zero so
    // charge/discharge direction flips.
    let tick = 0
    const entry = (endpointId: number, value: number, clusterId = 144, attributeId = 0x08) =>
      ({ nodeId: 10000, endpointId, clusterId, attributeId, value })
    const interval = setInterval(() => {
      tick++
      client.send(JSON.stringify({
        type: 'attribute_batch',
        data: [
          entry(13482, Math.round(1500000 + Math.random() * 600000)),   // PV String 1 DC, W·1000
          entry(13484, Math.round(2600000 * Math.sin(tick / 3))),       // Battery: ± charge/discharge
          // Battery state of charge, half-percent units (0..200), drifting around 75%.
          entry(13484, Math.round(150 + 30 * Math.sin(tick / 5)), 0x2f, 0x0c),
          // Dishwasher alternates between a run and standby so the badge/flow toggle live.
          { nodeId: 20002, endpointId: 1, clusterId: 144, attributeId: 0x08, value: Math.floor(tick / 3) % 2 ? 1150000 : 6000 },
          // The bridged dishwasher's Operational State (0x0060) and phase, as mirrored by the firmware.
          { nodeId: 50001, endpointId: 3, clusterId: 0x60, attributeId: 0x04, value: dishwasherCycle().state },
          { nodeId: 50001, endpointId: 3, clusterId: 0x60, attributeId: 0x01, value: dishwasherCycle().phase ?? 0 },
        ],
      }))
    }, 5000)

    // Simulate a device being commissioned 8 seconds after connection
    const commissionTimer = setTimeout(() => {
      client.send(JSON.stringify({
        type: 'device_commissioned',
        data: { nodeId: 30001, vendorName: 'Shelly', productName: 'Pro 1PM' },
      }))
    }, 8000)

    client.addEventListener('close', () => {
      console.log('Closing connection...')
      openAdrClients.delete(client)
      clearInterval(interval)
      clearTimeout(commissionTimer)
    })
  }),
]
