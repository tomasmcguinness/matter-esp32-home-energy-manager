// Shared helpers for the tariff data served by /api/tariff (Commodity Tariff
// schedule with any Commodity Price recordings laid over it).

import { useEffect, useState } from 'react'

export type TariffDay = {
  date: string
  assigned: boolean
  provider?: string
  label?: string
  currency?: number // ISO 4217 numeric
  decimals?: number // slot value / 10^decimals = price per kWh in currency units
  unit?: number     // 0 = kWh, 1 = kVAh
  forecast_slots?: number[] // slots priced from the provider's forecast, not recorded
  disconnected_min?: number // minutes the provider has been unreachable, 0 while connected
  forecast_until?: number   // Unix seconds its forecast runs to
  slots: (number | null)[] // 96 x 15-minute prices; empty when the day has no tariff
}

export const SLOT_MINUTES = 15

// How long a provider may be unreachable before it is worth saying so.
const DISCONNECTED_WARN_MIN = 15

// A warning when the tariff provider cannot be reached, or null.
export function providerWarning(day: TariffDay | null): string | null {
  const min = day?.assigned ? day.disconnected_min ?? 0 : 0
  if (!day || min < DISCONNECTED_WARN_MIN) return null
  const age = min < 120 ? `${min} minutes` : min < 48 * 60 ? `${Math.floor(min / 60)} hours` : `${Math.floor(min / 1440)} days`
  const now = Date.now() / 1000
  const rest = day.forecast_until === undefined
    ? ''
    : day.forecast_until > now
      ? ` Prices come from its saved forecast, which runs to ${new Date(day.forecast_until * 1000).toLocaleString(undefined, { dateStyle: 'medium', timeStyle: 'short' })}.`
      : ' Its saved forecast has run out, so new prices are not being recorded.'
  return `The tariff provider has been disconnected for ${age}.${rest}`
}

// Matter carries currency as the ISO 4217 numeric code; Intl needs the alpha code.
const ISO_4217: Record<number, string> = {
  36: 'AUD', 124: 'CAD', 156: 'CNY', 208: 'DKK', 344: 'HKD', 356: 'INR', 392: 'JPY',
  554: 'NZD', 578: 'NOK', 702: 'SGD', 710: 'ZAR', 752: 'SEK', 756: 'CHF', 826: 'GBP',
  840: 'USD', 978: 'EUR', 985: 'PLN',
}

// Format an amount in major currency units, e.g. £1.23. Unknown or missing
// currencies fall back to a plain number.
export function fmtMoney(amount: number, currency?: number, minDigits = 2, maxDigits = minDigits): string {
  const code = currency !== undefined ? ISO_4217[currency] : undefined
  if (code) {
    try {
      return new Intl.NumberFormat(undefined, {
        style: 'currency', currency: code,
        minimumFractionDigits: minDigits, maximumFractionDigits: maxDigits,
      }).format(amount)
    } catch { /* fall through */ }
  }
  return new Intl.NumberFormat(undefined, {
    useGrouping: false, minimumFractionDigits: minDigits, maximumFractionDigits: maxDigits,
  }).format(amount)
}

// Price per kWh for a slot in major currency units, or null when unpriced.
export function slotPrice(day: TariffDay, slot: number): number | null {
  const v = day.slots[slot]
  if (v === null || v === undefined) return null
  return v / Math.pow(10, day.decimals ?? 0)
}

// Per-kWh prices are shown exactly as the provider sent them (e.g. £0.3496), never
// rounded: at least 2 decimals, and as many more as the value has. The cap of 6
// only trims floating-point noise from dividing by 10^decimals.
export function fmtUnitPrice(price: number, currency?: number): string {
  return `${fmtMoney(price, currency, 2, 6)}/kWh`
}

export function currentSlot(now = new Date()): number {
  return Math.floor((now.getHours() * 60 + now.getMinutes()) / SLOT_MINUTES)
}

export function localDateString(d: Date): string {
  return `${d.getFullYear()}-${String(d.getMonth() + 1).padStart(2, '0')}-${String(d.getDate()).padStart(2, '0')}`
}

// The price per kWh in force now, refreshed every 5 minutes. price is null when
// the current slot is unpriced or no tariff data is available.
export function useCurrentPrice(): { price: number | null; currency?: number } {
  const [day, setDay] = useState<TariffDay | null>(null)
  const [slot, setSlot] = useState(currentSlot())

  useEffect(() => {
    const load = () => {
      setSlot(currentSlot())
      fetch(`/api/tariff?date=${localDateString(new Date())}`)
        .then(r => r.ok ? r.json() : Promise.reject())
        .then((d: TariffDay) => setDay(d))
        .catch(() => { })
    }
    load()
    const timer = setInterval(load, 5 * 60 * 1000)
    return () => clearInterval(timer)
  }, [])

  return { price: day ? slotPrice(day, slot) : null, currency: day?.currency }
}

// What the house is drawing right now and what it costs (GET /api/cost/now).
// Priced like the daily cost: import the house uses costs the current slot's
// price, battery output costs what its grid charge cost (solar is free), and the
// total is shared across loads by their share of consumption. Money is in major
// units; the price/cost fields are absent when the current slot is unpriced.
export type LiveCost = {
  available: boolean // false without a live grid reading
  complete?: boolean // false when a stream has no reading yet
  priced?: boolean
  currency?: number
  price?: number
  consumption_w?: number
  import_w?: number
  export_w?: number
  sources_w?: { grid: number; solar: number; battery: number }
  cost_per_hour?: number
  effective_price?: number // cost per kWh consumed; absent when nothing is drawn
  battery_price?: number // per kWh the battery delivers, from what its grid charge cost
  battery_charge_cost_per_hour?: number // import going into the battery, paid when it is used
  loads?: { id: string; name: string; power_w?: number; cost_per_hour?: number }[]
  unmonitored?: { power_w: number; cost_per_hour?: number }
}

// The live cost, polled every `intervalMs` (default 10 s). null until loaded.
export function useLiveCost(intervalMs = 10 * 1000): LiveCost | null {
  const [cost, setCost] = useState<LiveCost | null>(null)

  useEffect(() => {
    const load = () => {
      fetch('/api/cost/now')
        .then(r => r.ok ? r.json() : Promise.reject())
        .then((d: LiveCost) => setCost(d))
        .catch(() => { })
    }
    load()
    const timer = setInterval(load, intervalMs)
    return () => clearInterval(timer)
  }, [intervalMs])

  return cost
}

// A cost rate such as £0.12/h. Rates under 1 major unit get a third decimal so
// small loads don't all read £0.00/h.
export function fmtRate(perHour: number, currency?: number): string {
  return `${fmtMoney(perHour, currency, 2, perHour !== 0 && Math.abs(perHour) < 1 ? 3 : 2)}/h`
}

// Today per 15-minute slot (GET /api/cost/slots): energy used and its cost,
// priced like the daily cost (cost absent where the tariff has no price), PV
// generation, and the battery's state of charge (absent without a SoC log).
export type CostSlots = {
  date: string
  building: boolean
  priced?: boolean
  currency?: number
  slots?: { kwh: number; cost?: number; solar_kwh: number; soc_pct?: number }[]
}

// Today's per-slot cost, refreshed every 5 minutes (the HEM recomputes it on
// the same cadence). null until loaded.
export function useCostSlots(): CostSlots | null {
  const [data, setData] = useState<CostSlots | null>(null)
  useEffect(() => {
    const load = () => {
      fetch('/api/cost/slots')
        .then(r => r.ok ? r.json() : Promise.reject())
        .then((d: CostSlots) => setData(d))
        .catch(() => { })
    }
    load()
    const timer = setInterval(load, 5 * 60 * 1000)
    return () => clearInterval(timer)
  }, [])
  return data
}
