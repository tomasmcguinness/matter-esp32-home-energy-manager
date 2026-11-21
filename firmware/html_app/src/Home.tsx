import { useCallback, useEffect, useState } from 'react'
import { LinkedDeviceSelect } from './LinkedDeviceSelect'
import { linkedDeviceFromSettings, type LinkedDevice } from './linkedDevice'
import { deviceTypeName } from './deviceTypeName'
import { useSetup } from './setup'

type SimpleDevice = { nodeId: number; endpointId: number; label: string; name?: string; hasElectricalSensor: boolean; hasSolarPower: boolean; excludeFromScheduling?: boolean; excludeFromLearning?: boolean; linkedDevice?: LinkedDevice | null }

type SlotProps = {
  label: string
  description: string
  onConfigure?: () => void
}

function UnconfiguredSlot({ label, description, onConfigure }: SlotProps) {
  const [hovered, setHovered] = useState(false)
  return (
    <div
      onMouseEnter={() => setHovered(true)}
      onMouseLeave={() => setHovered(false)}
      onClick={onConfigure}
      style={{
        flex: 1,
        border: `2px dashed ${hovered ? '#64748b' : '#cbd5e1'}`,
        borderRadius: 10,
        padding: '20px 16px',
        display: 'flex',
        flexDirection: 'column',
        alignItems: 'center',
        gap: 8,
        cursor: onConfigure ? 'pointer' : 'default',
        background: hovered ? '#f8fafc' : '#fff',
        transition: 'border-color .15s, background .15s',
        minWidth: 0,
      }}
    >
      <div style={{ fontWeight: 600, fontSize: 14, color: '#1e293b' }}>{label}</div>
      <div style={{ fontSize: 12, color: '#94a3b8', textAlign: 'center', lineHeight: 1.4 }}>{description}</div>
      {onConfigure && (
        <div style={{
          marginTop: 8,
          fontSize: 11,
          fontWeight: 600,
          textTransform: 'uppercase',
          letterSpacing: '.06em',
          color: hovered ? '#3b82f6' : '#cbd5e1',
          transition: 'color .15s',
        }}>
          + Configure
        </div>
      )}
    </div>
  )
}

function TrashIcon() {
  return (
    <svg width="13" height="13" viewBox="0 0 24 24" fill="none" stroke="currentColor" strokeWidth="2" strokeLinecap="round" strokeLinejoin="round">
      <polyline points="3 6 5 6 21 6" />
      <path d="M19 6l-1 14a2 2 0 01-2 2H8a2 2 0 01-2-2L5 6" />
      <path d="M10 11v6M14 11v6" />
      <path d="M9 6V4a1 1 0 011-1h4a1 1 0 011 1v2" />
    </svg>
  )
}

// Asks before a slot's device is unassigned. Clicks are stopped at the overlay
// because it renders inside the slot card, whose own click opens the editor.
function ConfirmRemoveModal({ label, deviceName, onConfirm, onCancel }: { label: string; deviceName: string; onConfirm: () => void; onCancel: () => void }) {
  useEffect(() => {
    const onKey = (e: KeyboardEvent) => { if (e.key === 'Escape') onCancel() }
    window.addEventListener('keydown', onKey)
    return () => window.removeEventListener('keydown', onKey)
  }, [onCancel])

  return (
    <div
      onClick={e => { e.stopPropagation(); onCancel() }}
      style={{ position: 'fixed', inset: 0, background: 'rgba(0,0,0,0.4)', zIndex: 200, display: 'flex', alignItems: 'center', justifyContent: 'center', cursor: 'default' }}
    >
      <div
        onClick={e => e.stopPropagation()}
        role="alertdialog"
        aria-modal="true"
        aria-labelledby="confirm-remove-title"
        style={{ background: '#fff', borderRadius: 12, padding: 24, width: 380, maxWidth: '90vw', boxShadow: '0 8px 32px rgba(0,0,0,0.18)' }}
      >
        <h2 id="confirm-remove-title" style={{ margin: '0 0 4px', fontSize: 16, fontWeight: 700, color: '#1e293b' }}>Remove {label}?</h2>
        <p style={{ margin: '0 0 20px', fontSize: 13, color: '#64748b' }}>
          <strong style={{ color: '#1e293b' }}>{deviceName}</strong> will be unassigned from {label}. The device stays commissioned and can be assigned again later.
        </p>
        <div style={{ display: 'flex', gap: 8, justifyContent: 'flex-end' }}>
          <button autoFocus onClick={onCancel} style={{ padding: '8px 16px', borderRadius: 6, border: '1px solid #e2e8f0', background: '#fff', fontSize: 13, cursor: 'pointer' }}>Cancel</button>
          <button onClick={onConfirm} style={{ padding: '8px 16px', borderRadius: 6, border: 'none', background: '#ef4444', color: '#fff', fontSize: 13, fontWeight: 600, cursor: 'pointer' }}>Remove</button>
        </div>
      </div>
    </div>
  )
}

function ConfiguredSlot({ label, device, onReconfigure, onDelete }: { label: string; device: SimpleDevice; onReconfigure: () => void; onDelete: () => void }) {
  const [hovered, setHovered] = useState(false)
  const [trashHovered, setTrashHovered] = useState(false)
  const [confirmOpen, setConfirmOpen] = useState(false)
  return (
    <div
      onMouseEnter={() => setHovered(true)}
      onMouseLeave={() => setHovered(false)}
      onClick={onReconfigure}
      style={{
        flex: 1,
        position: 'relative',
        border: `2px solid ${hovered ? '#3b82f6' : '#86efac'}`,
        borderRadius: 10,
        padding: '20px 16px',
        display: 'flex',
        flexDirection: 'column',
        alignItems: 'center',
        gap: 6,
        cursor: 'pointer',
        background: '#f0fdf4',
        transition: 'border-color .15s',
        minWidth: 0,
      }}
    >
      <button
        onClick={e => { e.stopPropagation(); setConfirmOpen(true) }}
        onMouseEnter={() => setTrashHovered(true)}
        onMouseLeave={() => setTrashHovered(false)}
        title="Remove"
        style={{
          position: 'absolute',
          top: 8,
          right: 8,
          padding: 4,
          border: 'none',
          borderRadius: 4,
          background: 'none',
          cursor: 'pointer',
          color: trashHovered ? '#ef4444' : '#cbd5e1',
          transition: 'color .12s',
          display: 'flex',
          alignItems: 'center',
          justifyContent: 'center',
        }}
      >
        <TrashIcon />
      </button>
      <div style={{ fontSize: 10, fontWeight: 700, textTransform: 'uppercase', letterSpacing: '.08em', color: '#16a34a' }}>{label}</div>
      <div style={{ fontWeight: 600, fontSize: 14, color: '#1e293b', textAlign: 'center' }}>{device.name || device.label}</div>
      <div style={{ fontSize: 12, color: '#64748b' }}>
        Node 0x{device.nodeId.toString(16).toUpperCase()} &middot; EP {device.endpointId}
      </div>
      {device.linkedDevice && (
        <div style={{ fontSize: 12, color: '#64748b' }}>
          {deviceTypeName(device.linkedDevice.deviceType)}: {device.linkedDevice.label}
        </div>
      )}
      <div style={{ marginTop: 4, fontSize: 11, fontWeight: 600, textTransform: 'uppercase', letterSpacing: '.06em', color: hovered ? '#3b82f6' : '#94a3b8', transition: 'color .15s' }}>
        ✎ Edit
      </div>
      {confirmOpen && (
        <ConfirmRemoveModal
          label={label}
          deviceName={device.name || device.label}
          onConfirm={() => { setConfirmOpen(false); onDelete() }}
          onCancel={() => setConfirmOpen(false)}
        />
      )}
    </div>
  )
}

type EndpointModalProps = {
  initialSelected: SimpleDevice | null
  onSave: (device: SimpleDevice) => void
  onClose: () => void
}

// Picks one endpoint of a given device type and assigns it to a topology role
// via the matching /api/topology/<role> route.
function EndpointSelectModal({ title, description, emptyText, deviceTypeId, saveUrl, initialSelected, onSave, onClose }: EndpointModalProps & {
  title: string
  description: string
  emptyText: string
  deviceTypeId: string
  saveUrl: string
}) {
  type EndpointEntry = { nodeId: number; endpointId: number; label: string; deviceName: string }

  const [devices, setDevices] = useState<EndpointEntry[]>([])
  const [selected, setSelected] = useState<SimpleDevice | null>(initialSelected)
  const [loading, setLoading] = useState(true)
  const [saving, setSaving] = useState(false)
  const [error, setError] = useState<string | null>(null)

  useEffect(() => {
    fetch(`/api/devices/endpoints?deviceTypeId=${deviceTypeId}`)
      .then(r => r.ok ? r.json() : Promise.reject(`HTTP ${r.status}`))
      .then((data: { endpoints: EndpointEntry[] }) => {
        let entries = data.endpoints
        // The new endpoint excludes already-assigned sensors. If one is already
        // configured for this role, re-insert it at the top so the user can
        // reconfirm or switch to a different channel.
        if (initialSelected) {
          const alreadyListed = entries.some(
            e => e.nodeId === initialSelected.nodeId && e.endpointId === initialSelected.endpointId
          )
          if (!alreadyListed) {
            entries = [{ nodeId: initialSelected.nodeId, endpointId: initialSelected.endpointId, label: initialSelected.label, deviceName: '' }, ...entries]
          }
        }
        setDevices(entries)
        setLoading(false)
      })
      .catch((e: unknown) => {
        setError(e instanceof Error ? e.message : String(e))
        setLoading(false)
      })
  }, [deviceTypeId]) // eslint-disable-line react-hooks/exhaustive-deps -- initialSelected only seeds the list on open

  function handleSave() {
    if (!selected) return
    setSaving(true)
    fetch(saveUrl, {
      method: 'PUT',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ nodeId: selected.nodeId, endpointId: selected.endpointId, label: selected.label }),
    })
      .then(r => r.ok ? r.json() : Promise.reject(`HTTP ${r.status}`))
      .then(() => onSave(selected))
      .catch((e: unknown) => {
        setError(e instanceof Error ? e.message : String(e))
        setSaving(false)
      })
  }

  return (
    <div style={{ position: 'fixed', inset: 0, background: 'rgba(0,0,0,0.4)', zIndex: 200, display: 'flex', alignItems: 'center', justifyContent: 'center' }}>
      <div style={{ background: '#fff', borderRadius: 12, padding: 24, width: 380, maxWidth: '90vw', boxShadow: '0 8px 32px rgba(0,0,0,0.18)' }}>
        <h2 style={{ margin: '0 0 4px', fontSize: 16, fontWeight: 700, color: '#1e293b' }}>{title}</h2>
        <p style={{ margin: '0 0 16px', fontSize: 13, color: '#64748b' }}>{description}</p>
        {error && <div style={{ marginBottom: 12, padding: '8px 12px', background: '#fef2f2', border: '1px solid #fca5a5', borderRadius: 6, fontSize: 13, color: '#b91c1c' }}>{error}</div>}
        {loading && <p style={{ fontSize: 13, color: '#94a3b8' }}>Loading devices…</p>}
        {!loading && devices.length === 0 && <p style={{ fontSize: 13, color: '#94a3b8' }}>{emptyText}</p>}
        {!loading && devices.length > 0 && (
          <select
            value={selected ? `${selected.nodeId}-${selected.endpointId}` : ''}
            onChange={e => {
              const d = devices.find(x => `${x.nodeId}-${x.endpointId}` === e.target.value)
              setSelected(d ? { nodeId: d.nodeId, endpointId: d.endpointId, label: d.label || d.deviceName || `EP${d.endpointId}`, hasElectricalSensor: true, hasSolarPower: false } : null)
            }}
            style={{ width: '100%', padding: '10px 14px', borderRadius: 8, border: '1px solid #e2e8f0', background: '#fff', fontSize: 14, color: '#1e293b', marginBottom: 20 }}
          >
            <option value="">Select a device…</option>
            {devices.map(d => {
              const displayLabel = d.label || d.deviceName || `EP${d.endpointId}`
              return (
                <option key={`${d.nodeId}-${d.endpointId}`} value={`${d.nodeId}-${d.endpointId}`}>
                  {displayLabel} — Node 0x{d.nodeId.toString(16).toUpperCase()} · EP {d.endpointId}
                </option>
              )
            })}
          </select>
        )}
        <div style={{ display: 'flex', gap: 8, justifyContent: 'flex-end' }}>
          <button onClick={onClose} style={{ padding: '8px 16px', borderRadius: 6, border: '1px solid #e2e8f0', background: '#fff', fontSize: 13, cursor: 'pointer' }}>Cancel</button>
          <button
            onClick={handleSave}
            disabled={!selected || saving}
            style={{ padding: '8px 16px', borderRadius: 6, border: 'none', background: selected ? '#3b82f6' : '#cbd5e1', color: '#fff', fontSize: 13, fontWeight: 600, cursor: selected ? 'pointer' : 'not-allowed' }}
          >
            {saving ? 'Saving…' : 'Save'}
          </button>
        </div>
      </div>
    </div>
  )
}

function GridSensorModal(props: EndpointModalProps) {
  return (
    <EndpointSelectModal {...props}
      title="Select Grid Sensor"
      description="Choose the device that measures power at the grid connection."
      emptyText="No devices with power measurement found."
      deviceTypeId="0x0510"
      saveUrl="/api/topology/grid" />
  )
}

// Electrical Energy Tariff device type; its Commodity Tariff cluster prices the grid import.
function TariffModal(props: EndpointModalProps) {
  return (
    <EndpointSelectModal {...props}
      title="Select Tariff"
      description="Choose the device that publishes your electricity tariff (Commodity Tariff cluster)."
      emptyText="No Electrical Energy Tariff devices found."
      deviceTypeId="0x0513"
      saveUrl="/api/topology/tariff" />
  )
}

function SolarInverterModal({ initialSelected, onSave, onClose }: { initialSelected: SimpleDevice | null; onSave: (device: SimpleDevice) => void; onClose: () => void }) {
  type EndpointEntry = { nodeId: number; endpointId: number; label: string; deviceName: string }

  const [devices, setDevices] = useState<EndpointEntry[]>([])
  const [selected, setSelected] = useState<SimpleDevice | null>(initialSelected)
  const [loading, setLoading] = useState(true)
  const [saving, setSaving] = useState(false)
  const [error, setError] = useState<string | null>(null)

  useEffect(() => {
    fetch('/api/devices/endpoints?deviceTypeId=0x0017')
      .then(r => r.ok ? r.json() : Promise.reject(`HTTP ${r.status}`))
      .then((data: { endpoints: EndpointEntry[] }) => {
        let entries = data.endpoints
        // The new endpoint excludes already-assigned sensors. If one is already
        // configured as the solar inverter, re-insert it at the top so the user can
        // reconfirm or switch to a different channel.
        if (initialSelected) {
          const alreadyListed = entries.some(
            e => e.nodeId === initialSelected.nodeId && e.endpointId === initialSelected.endpointId
          )
          if (!alreadyListed) {
            entries = [{ nodeId: initialSelected.nodeId, endpointId: initialSelected.endpointId, label: initialSelected.label, deviceName: '' }, ...entries]
          }
        }
        setDevices(entries)
        setLoading(false)
      })
      .catch((e: unknown) => {
        setError(e instanceof Error ? e.message : String(e))
        setLoading(false)
      })
  }, [])

  function handleSave() {
    if (!selected) return
    setSaving(true)
    fetch('/api/topology/solar', {
      method: 'PUT',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ nodeId: selected.nodeId, endpointId: selected.endpointId, label: selected.label }),
    })
      .then(r => r.ok ? r.json() : Promise.reject(`HTTP ${r.status}`))
      .then(() => onSave(selected))
      .catch((e: unknown) => {
        setError(e instanceof Error ? e.message : String(e))
        setSaving(false)
      })
  }

  return (
    <div style={{ position: 'fixed', inset: 0, background: 'rgba(0,0,0,0.4)', zIndex: 200, display: 'flex', alignItems: 'center', justifyContent: 'center' }}>
      <div style={{ background: '#fff', borderRadius: 12, padding: 24, width: 380, maxWidth: '90vw', boxShadow: '0 8px 32px rgba(0,0,0,0.18)' }}>
        <h2 style={{ margin: '0 0 4px', fontSize: 16, fontWeight: 700, color: '#1e293b' }}>Select Solar Inverter</h2>
        <p style={{ margin: '0 0 16px', fontSize: 13, color: '#64748b' }}>Choose the device that measures power generated by your solar panels.</p>
        {error && <div style={{ marginBottom: 12, padding: '8px 12px', background: '#fef2f2', border: '1px solid #fca5a5', borderRadius: 6, fontSize: 13, color: '#b91c1c' }}>{error}</div>}
        {loading && <p style={{ fontSize: 13, color: '#94a3b8' }}>Loading devices…</p>}
        {!loading && devices.length === 0 && <p style={{ fontSize: 13, color: '#94a3b8' }}>No solar power devices found.</p>}
        {!loading && devices.length > 0 && (
          <select
            value={selected ? `${selected.nodeId}-${selected.endpointId}` : ''}
            onChange={e => {
              const d = devices.find(x => `${x.nodeId}-${x.endpointId}` === e.target.value)
              setSelected(d ? { nodeId: d.nodeId, endpointId: d.endpointId, label: d.label || d.deviceName || `EP${d.endpointId}`, hasElectricalSensor: false, hasSolarPower: true } : null)
            }}
            style={{ width: '100%', padding: '10px 14px', borderRadius: 8, border: '1px solid #e2e8f0', background: '#fff', fontSize: 14, color: '#1e293b', marginBottom: 20 }}
          >
            <option value="">Select a device…</option>
            {devices.map(d => {
              const displayLabel = d.label || d.deviceName || `EP${d.endpointId}`
              return (
                <option key={`${d.nodeId}-${d.endpointId}`} value={`${d.nodeId}-${d.endpointId}`}>
                  {displayLabel} — Node 0x{d.nodeId.toString(16).toUpperCase()} · EP {d.endpointId}
                </option>
              )
            })}
          </select>
        )}
        <div style={{ display: 'flex', gap: 8, justifyContent: 'flex-end' }}>
          <button onClick={onClose} style={{ padding: '8px 16px', borderRadius: 6, border: '1px solid #e2e8f0', background: '#fff', fontSize: 13, cursor: 'pointer' }}>Cancel</button>
          <button
            onClick={handleSave}
            disabled={!selected || saving}
            style={{ padding: '8px 16px', borderRadius: 6, border: 'none', background: selected ? '#3b82f6' : '#cbd5e1', color: '#fff', fontSize: 13, fontWeight: 600, cursor: selected ? 'pointer' : 'not-allowed' }}
          >
            {saving ? 'Saving…' : 'Save'}
          </button>
        </div>
      </div>
    </div>
  )
}

function EditApplianceModal({ slotLabel, topologyNodeId, nodeType, position, wire, sourceHandle, edgeId, initialSelected, onSave, onClose }: {
  slotLabel: string
  topologyNodeId: string
  // Kept as-is for a load that already exists on the canvas ('device' or 'appliance').
  nodeType: string
  position: { x: number; y: number }
  // Only a load created here is wired to the consumer unit. One that already
  // exists keeps whatever wiring it was given on the Topology canvas (it may
  // hang off a sub consumer unit, or not be wired yet).
  wire: boolean
  sourceHandle: string
  edgeId: string
  initialSelected: SimpleDevice | null
  onSave: (device: SimpleDevice) => void
  onClose: () => void
}) {
  type EndpointEntry = { nodeId: number; endpointId: number; label: string; deviceName: string }

  const [devices, setDevices] = useState<EndpointEntry[]>([])
  const [selected, setSelected] = useState<SimpleDevice | null>(initialSelected)
  // User-supplied friendly name. Seeded from any existing name, otherwise the device label.
  const [name, setName] = useState<string>(initialSelected?.name ?? initialSelected?.label ?? '')
  // Track whether the user has manually edited the name, so picking a different device
  // can re-seed the default name without clobbering a custom one.
  const [nameTouched, setNameTouched] = useState<boolean>(!!initialSelected?.name)
  // Non-deferrable appliances (hob, oven) the scheduler should ignore.
  const [excludeFromScheduling, setExcludeFromScheduling] = useState<boolean>(initialSelected?.excludeFromScheduling ?? false)
  // Optional Matter appliance (dishwasher, washing machine) whose program and phase the HEM learns from.
  const [linkedDevice, setLinkedDevice] = useState<LinkedDevice | null>(initialSelected?.linkedDevice ?? null)
  // Appliances that shouldn't be profiled at all. These are never scheduled either,
  // but excludeFromScheduling keeps its own value so unticking this restores it.
  const [excludeFromLearning, setExcludeFromLearning] = useState<boolean>(initialSelected?.excludeFromLearning ?? false)
  const [loading, setLoading] = useState(true)
  const [saving, setSaving] = useState(false)
  const [error, setError] = useState<string | null>(null)

  useEffect(() => {
    fetch('/api/devices/endpoints?deviceTypeId=0x0510')
      .then(r => r.ok ? r.json() : Promise.reject(`HTTP ${r.status}`))
      .then((data: { endpoints: EndpointEntry[] }) => {
        let entries = data.endpoints
        // The endpoint list already excludes any endpoint assigned to another topology
        // node. If this slot is already configured, re-insert its sensor at the top so the
        // user can reconfirm or switch to a different channel.
        if (initialSelected) {
          const alreadyListed = entries.some(
            e => e.nodeId === initialSelected.nodeId && e.endpointId === initialSelected.endpointId
          )
          if (!alreadyListed) {
            entries = [{ nodeId: initialSelected.nodeId, endpointId: initialSelected.endpointId, label: initialSelected.label, deviceName: '' }, ...entries]
          }
        }
        setDevices(entries)
        setLoading(false)
      })
      .catch((e: unknown) => {
        setError(e instanceof Error ? e.message : String(e))
        setLoading(false)
      })
  }, [])

  function handleSave() {
    if (!selected) return
    setSaving(true)
    // Fall back to the device label when the user left the name blank.
    const resolvedName = name.trim() || selected.label
    fetch(`/api/nodes/${topologyNodeId}`, {
      method: 'PUT',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({
        x: position.x,
        y: position.y,
        // The backend replaces the whole settings object (no merge), so send every field.
        settings: {
          label: selected.label, name: resolvedName, type: nodeType, nodeId: selected.nodeId, endpointId: selected.endpointId, excludeFromScheduling, excludeFromLearning,
          ...(linkedDevice ? { device: linkedDevice } : {}),
        },
      }),
    })
      .then(r => r.ok ? r.json() : Promise.reject(`HTTP ${r.status}`))
      // Wire a new appliance to the Consumer Unit so the power-flow topology is complete.
      .then(() => wire
        ? fetch('/api/edges', {
            method: 'POST',
            headers: { 'Content-Type': 'application/json' },
            body: JSON.stringify({ id: edgeId, source: 'consumer_unit', sourceHandle, target: topologyNodeId, targetHandle: 'power-in' }),
          }).then(r => r.ok ? r.json() : Promise.reject(`HTTP ${r.status}`))
        : undefined)
      .then(() => onSave({ ...selected, name: resolvedName, excludeFromScheduling, excludeFromLearning, linkedDevice }))
      .catch((e: unknown) => {
        setError(e instanceof Error ? e.message : String(e))
        setSaving(false)
      })
  }

  return (
    <div style={{ position: 'fixed', inset: 0, background: 'rgba(0,0,0,0.4)', zIndex: 200, display: 'flex', alignItems: 'center', justifyContent: 'center' }}>
      <div style={{ background: '#fff', borderRadius: 12, padding: 24, width: 380, maxWidth: '90vw', boxShadow: '0 8px 32px rgba(0,0,0,0.18)' }}>
        <h2 style={{ margin: '0 0 4px', fontSize: 16, fontWeight: 700, color: '#1e293b' }}>Edit {slotLabel}</h2>
        
        
        <p style={{ margin: '0 0 16px', fontSize: 13, color: '#64748b' }}>Choose the device that measures power used by this appliance.</p>
        <label style={{ display: 'block', marginBottom: 16 }}>
          <span style={{ display: 'block', fontSize: 12, fontWeight: 600, color: '#475569', marginBottom: 4 }}>Appliance name</span>
          <input
            type="text"
            value={name}
            placeholder="e.g. Dishwasher"
            onChange={e => { setName(e.target.value); setNameTouched(true) }}
            style={{ width: '100%', boxSizing: 'border-box', padding: '8px 12px', borderRadius: 6, border: '1px solid #e2e8f0', fontSize: 14, color: '#1e293b' }}
          />
        </label>
        <label style={{ display: 'flex', alignItems: 'flex-start', gap: 8, marginBottom: 12, cursor: 'pointer' }}>
          <input
            type="checkbox"
            checked={excludeFromLearning}
            onChange={e => setExcludeFromLearning(e.target.checked)}
            style={{ marginTop: 2 }}
          />
          <span style={{ fontSize: 13, color: '#1e293b' }}>
            Exclude from learning
            <span style={{ display: 'block', fontSize: 12, color: '#64748b' }}>Don't build a usage profile for this appliance. It won't be scheduled either.</span>
          </span>
        </label>
        <label style={{ display: 'flex', alignItems: 'flex-start', gap: 8, marginBottom: 16, cursor: excludeFromLearning ? 'not-allowed' : 'pointer' }}>
          <input
            type="checkbox"
            checked={excludeFromScheduling || excludeFromLearning}
            disabled={excludeFromLearning}
            onChange={e => setExcludeFromScheduling(e.target.checked)}
            style={{ marginTop: 2 }}
          />
          <span style={{ fontSize: 13, color: '#1e293b' }}>
            Exclude from scheduling
            <span style={{ display: 'block', fontSize: 12, color: '#64748b' }}>For appliances like a hob or oven that can't be deferred.</span>
          </span>
        </label>
        <label style={{ display: 'block', marginBottom: 16 }}>
          <span style={{ display: 'block', fontSize: 12, fontWeight: 600, color: '#475569', marginBottom: 4 }}>Linked appliance (optional)</span>
          <LinkedDeviceSelect
            value={linkedDevice}
            onChange={setLinkedDevice}
            style={{ width: '100%', boxSizing: 'border-box', padding: '8px 12px', borderRadius: 6, border: '1px solid #e2e8f0', fontSize: 14, color: '#1e293b', background: '#fff' }}
          />
          <span style={{ display: 'block', fontSize: 12, color: '#64748b', marginTop: 4 }}>A Matter dishwasher or washing machine. Its program and phase are learned alongside the power.</span>
        </label>
        {error && <div style={{ marginBottom: 12, padding: '8px 12px', background: '#fef2f2', border: '1px solid #fca5a5', borderRadius: 6, fontSize: 13, color: '#b91c1c' }}>{error}</div>}
        {loading && <p style={{ fontSize: 13, color: '#94a3b8' }}>Loading devices…</p>}
        {!loading && devices.length === 0 && <p style={{ fontSize: 13, color: '#94a3b8' }}>No devices with power measurement found.</p>}
        {!loading && devices.length > 0 && (
          <div style={{ display: 'flex', flexDirection: 'column', gap: 8, marginBottom: 20 }}>
            {devices.map(d => {
              const displayLabel = d.label || d.deviceName || `EP${d.endpointId}`
              const isSelected = selected?.nodeId === d.nodeId && selected?.endpointId === d.endpointId
              return (
                <div
                  key={`${d.nodeId}-${d.endpointId}`}
                  onClick={() => {
                    setSelected({ nodeId: d.nodeId, endpointId: d.endpointId, label: displayLabel, hasElectricalSensor: true, hasSolarPower: false })
                    // Default the name to the device label until the user types their own.
                    if (!nameTouched) setName(displayLabel)
                  }}
                  style={{
                    padding: '10px 14px', borderRadius: 8, cursor: 'pointer',
                    border: `2px solid ${isSelected ? '#3b82f6' : '#e2e8f0'}`,
                    background: isSelected ? '#eff6ff' : '#fff',
                    transition: 'border-color .12s, background .12s',
                  }}
                >
                  <div style={{ fontWeight: 600, fontSize: 14, color: '#1e293b' }}>{displayLabel}</div>
                  <div style={{ fontSize: 12, color: '#94a3b8', marginTop: 2 }}>
                    Node 0x{d.nodeId.toString(16).toUpperCase()} &middot; EP {d.endpointId}
                  </div>
                </div>
              )
            })}
          </div>
        )}
        <div style={{ display: 'flex', gap: 8, justifyContent: 'flex-end' }}>
          <button onClick={onClose} style={{ padding: '8px 16px', borderRadius: 6, border: '1px solid #e2e8f0', background: '#fff', fontSize: 13, cursor: 'pointer' }}>Cancel</button>
          <button
            onClick={handleSave}
            disabled={!selected || saving}
            style={{ padding: '8px 16px', borderRadius: 6, border: 'none', background: selected ? '#3b82f6' : '#cbd5e1', color: '#fff', fontSize: 13, fontWeight: 600, cursor: selected ? 'pointer' : 'not-allowed' }}
          >
            {saving ? 'Saving…' : 'Save'}
          </button>
        </div>
      </div>
    </div>
  )
}

function SectionLabel({ children }: { children: string }) {
  return (
    <div style={{
      fontSize: 10,
      fontWeight: 700,
      textTransform: 'uppercase',
      letterSpacing: '.1em',
      color: '#94a3b8',
      marginBottom: 12,
    }}>
      {children}
    </div>
  )
}

function FlowArrow() {
  return (
    <div style={{ display: 'flex', justifyContent: 'center', alignItems: 'center', height: 36 }}>
      <div style={{ display: 'flex', flexDirection: 'column', alignItems: 'center', gap: 0 }}>
        <div style={{ width: 2, height: 20, background: '#cbd5e1' }} />
        <div style={{
          width: 0,
          height: 0,
          borderLeft: '6px solid transparent',
          borderRight: '6px solid transparent',
          borderTop: '8px solid #cbd5e1',
        }} />
      </div>
    </div>
  )
}

// Must match CU_CIRCUITS in Topology.tsx: each slot hangs off its own circuit handle.
const APPLIANCE_SLOTS = Array.from({ length: 10 }, (_, i) => `Appliance ${i + 1}`)
const SLOTS_PER_ROW = 5
// Loads added on the Topology canvas can run past the fixed slots.
const slotLabel = (slot: number) => APPLIANCE_SLOTS[slot] ?? `Appliance ${slot + 1}`

// Stable topology identifiers for each appliance slot (index 0 => "appliance_1", ...).
// Each appliance hangs off its own Consumer Unit circuit handle.
const applianceNodeId = (slot: number) => `appliance_${slot + 1}`
const applianceCircuitHandle = (slot: number) => `circuit_${slot + 1}`

type SavedNode = { id: string; x?: number; y?: number; settings?: { label?: string; name?: string; type?: string; nodeId?: number; endpointId?: number; excludeFromScheduling?: boolean; excludeFromLearning?: boolean; device?: unknown } }
type SavedEdge = { id: string; source: string; target: string; sourceHandle?: string; targetHandle?: string }

// A load shown in an appliance slot, with the topology node behind it.
type ApplianceSlot = { graphId: string; type: string; x?: number; y?: number; device: SimpleDevice }

const CU_ID = 'consumer_unit'
const LOAD_TYPES = ['device', 'appliance']
// Consumer unit handles that carry a supply, not a load (as in the firmware's
// appliance enumeration): a meter on one of these is not an appliance.
const isSupplyHandle = (handle?: string) => !!handle && /^(grid|solar|battery)/.test(handle)

// Lay the graph's loads out across the appliance slots. A load is any metered
// device/appliance node, however it was created: here (ids appliance_N, which
// keep slot N) or with "Add load" on the Topology canvas (ids node_N, which take
// the remaining empty slots in creation order, then extend past the last one).
function applianceSlots(nodes: SavedNode[], edges: SavedEdge[]): (ApplianceSlot | null)[] {
  const supplyIds = new Set<string>(['grid_meter'])
  for (const e of edges) {
    if (e.target === CU_ID && isSupplyHandle(e.targetHandle)) supplyIds.add(e.source)
    if (e.source === CU_ID && isSupplyHandle(e.sourceHandle)) supplyIds.add(e.target)
  }

  const slots: (ApplianceSlot | null)[] = APPLIANCE_SLOTS.map(() => null)
  const others: ApplianceSlot[] = []
  for (const n of nodes) {
    const s = n.settings
    if (!s || !LOAD_TYPES.includes(s.type ?? '') || supplyIds.has(n.id)) continue
    if (s.nodeId === undefined || s.endpointId === undefined || !s.label) continue
    const slot: ApplianceSlot = {
      graphId: n.id, type: s.type!, x: n.x, y: n.y,
      device: {
        nodeId: s.nodeId, endpointId: s.endpointId, label: s.label, name: s.name, hasElectricalSensor: true, hasSolarPower: false,
        excludeFromScheduling: s.excludeFromScheduling === true, excludeFromLearning: s.excludeFromLearning === true, linkedDevice: linkedDeviceFromSettings(s),
      },
    }
    const own = n.id.match(/^appliance_(\d+)$/)
    const index = own ? parseInt(own[1]) - 1 : -1
    if (index >= 0 && index < slots.length) slots[index] = slot
    else others.push(slot)
  }

  const order = (id: string) => parseInt(id.match(/(\d+)$/)?.[1] ?? '0')
  others.sort((a, b) => order(a.graphId) - order(b.graphId))
  for (const o of others) {
    const free = slots.indexOf(null)
    if (free >= 0 && free < APPLIANCE_SLOTS.length) slots[free] = o
    else slots.push(o)
  }
  return slots
}

function Home() {
  const [gridModalOpen, setGridModalOpen] = useState(false)
  const [gridSensor, setGridSensor] = useState<SimpleDevice | null>(null)
  const [solarModalOpen, setSolarModalOpen] = useState(false)
  const [solarInverter, setSolarInverter] = useState<SimpleDevice | null>(null)
  const [tariffModalOpen, setTariffModalOpen] = useState(false)
  const [tariff, setTariff] = useState<SimpleDevice | null>(null)
  const [appliances, setAppliances] = useState<(ApplianceSlot | null)[]>(() => APPLIANCE_SLOTS.map(() => null))
  const [edges, setEdges] = useState<SavedEdge[]>([])
  const [applianceModalSlot, setApplianceModalSlot] = useState<number | null>(null)
  // Consumer Unit position, used to place newly created appliance nodes on the canvas.
  const [cuPos, setCuPos] = useState<{ x: number; y: number }>({ x: 0, y: 0 })
  // Tabs appear as things are configured, so tell the nav after every change.
  const { refresh: refreshSetup } = useSetup()

  const loadTopology = useCallback(() => {
    fetch('/api/nodes')
      .then(r => r.ok ? r.json() : Promise.reject())
      .then((data: { nodes: SavedNode[]; edges?: SavedEdge[] }) => {
        const gm = data.nodes.find(n => n.id === 'grid_meter')
        if (gm?.settings?.nodeId !== undefined && gm.settings.endpointId !== undefined && gm.settings.label) {
          setGridSensor({ nodeId: gm.settings.nodeId as number, endpointId: gm.settings.endpointId as number, label: gm.settings.label as string, hasElectricalSensor: true, hasSolarPower: false })
        }
        const si = data.nodes.find(n => n.id === 'solar_inverter')
        if (si?.settings?.nodeId !== undefined && si.settings.endpointId !== undefined && si.settings.label) {
          setSolarInverter({ nodeId: si.settings.nodeId as number, endpointId: si.settings.endpointId as number, label: si.settings.label as string, hasElectricalSensor: false, hasSolarPower: true })
        }
        const tn = data.nodes.find(n => n.id === 'tariff')
        if (tn?.settings?.nodeId !== undefined && tn.settings.endpointId !== undefined && tn.settings.label) {
          setTariff({ nodeId: tn.settings.nodeId as number, endpointId: tn.settings.endpointId as number, label: tn.settings.label as string, hasElectricalSensor: false, hasSolarPower: false })
        }
        const cu = data.nodes.find(n => n.id === 'consumer_unit')
        if (cu?.x !== undefined && cu.y !== undefined) {
          setCuPos({ x: cu.x, y: cu.y })
        }
        setEdges(data.edges ?? [])
        setAppliances(applianceSlots(data.nodes, data.edges ?? []))
      })
      .catch(() => { })
  }, [])

  useEffect(() => { loadTopology() }, [loadTopology])

  function handleGridSave(device: SimpleDevice) {
    setGridSensor(device)
    setGridModalOpen(false)
    refreshSetup()
  }

  function handleSolarSave(device: SimpleDevice) {
    setSolarInverter(device)
    setSolarModalOpen(false)
    refreshSetup()
  }

  // Slots are derived from the graph, so re-read it after any change.
  function handleApplianceSave() {
    setApplianceModalSlot(null)
    loadTopology()
    refreshSetup()
  }

  function handleApplianceDelete(slot: number) {
    const graphId = appliances[slot]?.graphId
    if (!graphId) return
    // The load may be wired anywhere (a CU circuit, a sub consumer unit), so drop
    // every edge touching it rather than assuming the slot's own circuit.
    const touching = edges.filter(e => e.source === graphId || e.target === graphId)
    Promise.all(touching.map(e => fetch(`/api/edges/${e.id}`, { method: 'DELETE' })))
      .then(() => fetch(`/api/nodes/${graphId}`, { method: 'DELETE' }))
      .then(() => { loadTopology(); refreshSetup() })
      .catch(() => { })
  }

  // The consumer unit circuit a new appliance in this slot is wired to: the
  // slot's own if it is free, otherwise the first circuit nothing hangs off.
  function freeCircuitHandle(slot: number): string {
    const used = new Set(edges.filter(e => e.source === CU_ID).map(e => e.sourceHandle))
    const own = applianceCircuitHandle(slot)
    if (!used.has(own)) return own
    return APPLIANCE_SLOTS.map((_, i) => applianceCircuitHandle(i)).find(h => !used.has(h)) ?? own
  }

  function handleGridDelete() {
    fetch('/api/edges/grid_meter-power-out-consumer_unit-grid', { method: 'DELETE' })
      .then(() => fetch('/api/nodes/grid_meter', { method: 'DELETE' }))
      .then(() => { setGridSensor(null); refreshSetup() })
      .catch(() => { })
  }

  function handleTariffSave(device: SimpleDevice) {
    setTariff(device)
    setTariffModalOpen(false)
    refreshSetup()
  }

  function handleTariffDelete() {
    fetch('/api/edges/tariff-tariff-out-consumer_unit-tariff', { method: 'DELETE' })
      .then(() => fetch('/api/nodes/tariff', { method: 'DELETE' }))
      .then(() => { setTariff(null); refreshSetup() })
      .catch(() => { })
  }

  function handleSolarDelete() {
    fetch('/api/edges/solar_inverter-power-out-consumer_unit-solar_input', { method: 'DELETE' })
      .then(() => fetch('/api/nodes/solar_inverter', { method: 'DELETE' }))
      .then(() => { setSolarInverter(null); refreshSetup() })
      .catch(() => { })
  }

  return (
    <div style={{ padding: '32px 40px', maxWidth: 900, margin: '0 auto' }}>
      {gridModalOpen && (
        <GridSensorModal
          initialSelected={gridSensor}
          onSave={handleGridSave}
          onClose={() => setGridModalOpen(false)}
        />
      )}
      {solarModalOpen && (
        <SolarInverterModal
          initialSelected={solarInverter}
          onSave={handleSolarSave}
          onClose={() => setSolarModalOpen(false)}
        />
      )}
      {tariffModalOpen && (
        <TariffModal
          initialSelected={tariff}
          onSave={handleTariffSave}
          onClose={() => setTariffModalOpen(false)}
        />
      )}
      {applianceModalSlot !== null && (() => {
        const slot = applianceModalSlot
        const existing = appliances[slot]
        const graphId = existing?.graphId ?? applianceNodeId(slot)
        const handle = freeCircuitHandle(slot)
        return (
          <EditApplianceModal
            slotLabel={slotLabel(slot)}
            topologyNodeId={graphId}
            nodeType={existing?.type ?? 'appliance'}
            // An existing load stays where it is on the canvas.
            position={existing?.x !== undefined && existing.y !== undefined
              ? { x: existing.x, y: existing.y }
              : {
                x: cuPos.x + ((slot % SLOTS_PER_ROW) - 2) * 170,
                y: cuPos.y + 200 + Math.floor(slot / SLOTS_PER_ROW) * 150,
              }}
            wire={!existing}
            sourceHandle={handle}
            edgeId={`consumer_unit-${handle}-${graphId}-power-in`}
            initialSelected={existing?.device ?? null}
            onSave={handleApplianceSave}
            onClose={() => setApplianceModalSlot(null)}
          />
        )
      })()}

      {/* Inputs */}
      <section>
        <SectionLabel>Inputs</SectionLabel>
        <div style={{ display: 'flex', gap: 16 }}>
          {gridSensor ? (
            <ConfiguredSlot label="Grid" device={gridSensor} onReconfigure={() => setGridModalOpen(true)} onDelete={handleGridDelete} />
          ) : (
            <UnconfiguredSlot
              label="Grid"
              description="Device measuring power imported from or exported to the grid"
              onConfigure={() => setGridModalOpen(true)}
            />
          )}
          {solarInverter ? (
            <ConfiguredSlot label="Solar Inverter" device={solarInverter} onReconfigure={() => setSolarModalOpen(true)} onDelete={handleSolarDelete} />
          ) : (
            <UnconfiguredSlot
              label="Solar Inverter"
              description="Device measuring power generated by your solar panels"
              onConfigure={() => setSolarModalOpen(true)}
            />
          )}
          {tariff ? (
            <ConfiguredSlot label="Tariff" device={tariff} onReconfigure={() => setTariffModalOpen(true)} onDelete={handleTariffDelete} />
          ) : (
            <UnconfiguredSlot
              label="Tariff"
              description="Device publishing your electricity prices"
              onConfigure={() => setTariffModalOpen(true)}
            />
          )}
        </div>
      </section>


      <FlowArrow />

      {/* Consumer Unit */}
      <section style={{ display: 'flex', justifyContent: 'center' }}>
        <div style={{
          border: '2px solid #1e293b',
          borderRadius: 10,
          padding: '16px 48px',
          textAlign: 'center',
          background: '#fff',
          minWidth: 200,
        }}>
          <div style={{ fontWeight: 700, fontSize: 14, color: '#1e293b' }}>Consumer Unit</div>
          <div style={{ fontSize: 12, color: '#64748b', marginTop: 4 }}>Main distribution board</div>
        </div>
      </section>

      <FlowArrow />

      {/* Loads */}
      <section>
        <SectionLabel>Loads</SectionLabel>
        <div style={{ display: 'grid', gridTemplateColumns: `repeat(${SLOTS_PER_ROW}, minmax(0, 1fr))`, gap: 12 }}>
          {appliances.map((appliance, slot) => {
            const name = slotLabel(slot)
            const device = appliance?.device
            return device ? (
              <ConfiguredSlot
                key={name}
                label={name}
                device={device}
                onReconfigure={() => setApplianceModalSlot(slot)}
                onDelete={() => handleApplianceDelete(slot)}
              />
            ) : (
              <UnconfiguredSlot
                key={name}
                label={name}
                description="Assign a device to monitor this load"
                onConfigure={() => setApplianceModalSlot(slot)}
              />
            )
          })}
        </div>
      </section>

    </div>
  )
}

export default Home
