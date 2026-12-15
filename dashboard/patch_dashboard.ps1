$file = "src\App.tsx"
$content = [System.IO.File]::ReadAllText((Resolve-Path $file), [System.Text.Encoding]::UTF8)

if ($content -notmatch "EVENTS_URL") {
    $content = $content.Replace(
        'const LOGS_URL      = `${FIREBASE_BASE_URL}/logs.json`;',
        "const LOGS_URL      = `${FIREBASE_BASE_URL}/logs.json`;`r`nconst EVENTS_URL    = `${FIREBASE_BASE_URL}/events.json`;"
    )
}

$oldTypes = 'type Relays = { fan: boolean; heat: boolean; cool: boolean };'
$newTypes = 'type Relays = { fan: boolean; heat: boolean; cool: boolean; acPower?: boolean; acMode?: "HEAT" | "COOL"; acSetTemp?: number; humidifier?: boolean };'
if ($content.Contains($oldTypes)) { $content = $content.Replace($oldTypes, $newTypes) }

$climateStart = $content.IndexOf("function Climate({ s, onDispatch }")
$climateEnd = $content.IndexOf("function Trends({ s }")
if ($climateStart -gt 0 -and $climateEnd -gt $climateStart) {
    $newClimate = @'
function Climate({ s, onDispatch }: {
  s: Sim;
  onDispatch: (patch: { mode?: Mode; target?: number; targetHum?: number; relays?: Relays; operatorNote?: string }) => void;
}) {
  const manual = s.mode === "MANUAL";
  const acPower = s.relays.acPower ?? (s.relays.heat || s.relays.cool);
  const acMode: "HEAT" | "COOL" = s.relays.acMode ?? (s.relays.cool ? "COOL" : "HEAT");
  const acSetTemp = s.relays.acSetTemp ?? Math.round(s.target);
  const humidifierOn = s.relays.humidifier ?? s.relays.fan;

  const setTarget = (v: number) => {
    const nextT = clamp(Math.round(v * 2) / 2, 18, 32);
    onDispatch({
      target: nextT,
      relays: { ...s.relays, acSetTemp: clamp(Math.round(nextT), 16, 30) },
    });
  };
  const setTargetHum = (v: number) => onDispatch({ targetHum: clamp(Math.round(v), H_MIN, H_MAX) });

  const toggleAcPower = () => {
    if (!manual) return;
    const nextPower = !acPower;
    onDispatch({
      relays: {
        ...s.relays,
        acPower: nextPower,
        acMode,
        acSetTemp,
        heat: nextPower && acMode === "HEAT",
        cool: nextPower && acMode === "COOL",
      },
    });
  };

  const setAcMode = (nextMode: "HEAT" | "COOL") => {
    if (!manual) return;
    onDispatch({
      relays: {
        ...s.relays,
        acPower: true,
        acMode: nextMode,
        acSetTemp,
        heat: nextMode === "HEAT",
        cool: nextMode === "COOL",
      },
    });
  };

  const stepAcTemp = (delta: number) => {
    if (!manual) return;
    const nextAcT = clamp(acSetTemp + delta, 16, 30);
    onDispatch({
      target: nextAcT,
      relays: {
        ...s.relays,
        acPower: true,
        acMode,
        acSetTemp: nextAcT,
        heat: acMode === "HEAT",
        cool: acMode === "COOL",
      },
    });
  };

  const toggleHumidifier = () => {
    if (!manual) return;
    const nextH = !humidifierOn;
    onDispatch({
      relays: {
        ...s.relays,
        humidifier: nextH,
        fan: nextH,
      },
    });
  };

  return (
    <div className="grid gap-5 lg:grid-cols-2">
      <div className="space-y-5">
        <Setpoint id="temp" label="Target temperature (synced with AUX AC)" target={s.target} current={s.temp} min={18} max={32} step={0.5} digits={1}
          unit="°C" tick="°" color={C.teal} onChange={setTarget}
          note="Adjusting target updates chamber bounds and sends the setpoint directly to the AUX split-unit AC." />
        <Setpoint id="hum" label="Target humidity (Humidifier / Mister)" target={s.targetHum} current={s.hum} min={H_MIN} max={H_MAX} step={1} digits={0}
          unit="% RH" tick="%" color={C.warn} onChange={setTargetHum}
          note="Ideal BSF range is 60–70 % RH. Auto safety cap: max 10 min misting + 5 min soak pause." />
      </div>

      <div className="space-y-5">
        <Card>
          <Label>Control mode</Label>
          <div className="mt-3 grid grid-cols-2 gap-1 rounded-lg border border-[#28415C] bg-[#101B2A] p-1">
            {(["AUTO", "MANUAL"] as Mode[]).map((m) => (
              <button key={m} onClick={() => onDispatch({ mode: m })}
                className={`rounded-md py-2.5 text-sm font-semibold tracking-wider transition ${s.mode === m ? "bg-[#40D6C3] text-[#101B2A] shadow-[0_0_14px_rgba(64,214,195,0.45)]" : "text-[#A9BBCD] hover:text-[#F4F7FA]"}`}
                style={{ fontFamily: MONO }}>{m}</button>
            ))}
          </div>
          <p className="mt-3 flex items-start gap-2 text-xs text-[#A9BBCD]">
            {manual ? <AlertTriangle size={14} className="mt-0.5 shrink-0 text-[#F39C12]" /> : <Cpu size={14} className="mt-0.5 shrink-0 text-[#40D6C3]" />}
            {manual ? "Manual override active. Control AUX AC power/mode/temp and Humidifier contactor below." : "AUTO active: 5-min AC anti-short-cycle protection & 10-min Humidifier safety cap enforced."}
          </p>
        </Card>

        <Card>
          <div className="flex items-center justify-between">
            <Label>AUX Split-Unit AC (IR Control)</Label>
            {!manual && <span className="flex items-center gap-1 text-xs text-[#A9BBCD]"><Lock size={12} /> Locked in AUTO</span>}
          </div>

          <div className="mt-3 space-y-3">
            <button disabled={!manual} onClick={toggleAcPower} aria-pressed={acPower}
              className={`flex w-full items-center gap-3 rounded-lg border px-3 py-3 text-left transition ${manual ? "hover:border-[#40D6C3]/60" : "cursor-not-allowed opacity-60"}`}
              style={{ borderColor: acPower ? `${C.teal}77` : C.border, background: acPower ? `${C.teal}12` : C.base }}>
              <Power size={18} style={{ color: acPower ? C.teal : "#56708C" }} />
              <span className="flex-1 text-sm text-[#F4F7FA]">AUX AC Power</span>
              <span className="text-[11px] font-semibold tracking-widest" style={{ fontFamily: MONO, color: acPower ? C.teal : "#56708C" }}>
                {acPower ? `ON (${acMode} ${acSetTemp}°C)` : "OFF"}
              </span>
              <span className="relative h-5 w-9 rounded-full border border-[#28415C] bg-[#101B2A]">
                <span className="absolute top-0.5 h-3.5 w-3.5 rounded-full transition-all" style={{ left: acPower ? 18 : 2, background: acPower ? C.teal : "#56708C" }} />
              </span>
            </button>

            <div className="grid grid-cols-2 gap-2">
              <button disabled={!manual} onClick={() => setAcMode("HEAT")}
                className={`flex items-center justify-center gap-2 rounded-lg border py-2.5 text-xs font-semibold transition ${!manual ? "cursor-not-allowed opacity-60" : ""}`}
                style={{
                  borderColor: acPower && acMode === "HEAT" ? C.warn : C.border,
                  background: acPower && acMode === "HEAT" ? `${C.warn}20` : C.base,
                  color: acPower && acMode === "HEAT" ? C.warn : C.muted,
                }}>
                <Flame size={15} /> AC HEAT
              </button>
              <button disabled={!manual} onClick={() => setAcMode("COOL")}
                className={`flex items-center justify-center gap-2 rounded-lg border py-2.5 text-xs font-semibold transition ${!manual ? "cursor-not-allowed opacity-60" : ""}`}
                style={{
                  borderColor: acPower && acMode === "COOL" ? C.chill : C.border,
                  background: acPower && acMode === "COOL" ? `${C.chill}20` : C.base,
                  color: acPower && acMode === "COOL" ? C.chill : C.muted,
                }}>
                <Snowflake size={15} /> AC COOL
              </button>
            </div>

            <div className="flex items-center justify-between rounded-lg border border-[#28415C] bg-[#101B2A] px-3 py-2">
              <span className="text-xs text-[#A9BBCD]">AC IR Setpoint</span>
              <div className="flex items-center gap-2">
                <button disabled={!manual} onClick={() => stepAcTemp(-1)} className="flex h-8 w-8 items-center justify-center rounded border border-[#28415C] text-[#F4F7FA] disabled:opacity-40"><Minus size={14} /></button>
                <span className="w-12 text-center text-sm font-semibold text-[#40D6C3]" style={{ fontFamily: MONO }}>{acSetTemp}°C</span>
                <button disabled={!manual} onClick={() => stepAcTemp(1)} className="flex h-8 w-8 items-center justify-center rounded border border-[#28415C] text-[#F4F7FA] disabled:opacity-40"><Plus size={14} /></button>
              </div>
            </div>
          </div>
        </Card>

        <Card>
          <div className="flex items-center justify-between">
            <Label>Humidifier / Mister (Relay CH2 → Contactor)</Label>
            {!manual && <span className="flex items-center gap-1 text-xs text-[#A9BBCD]"><Lock size={12} /> Locked in AUTO</span>}
          </div>
          <div className="mt-3">
            <button disabled={!manual} onClick={toggleHumidifier} aria-pressed={humidifierOn}
              className={`flex w-full items-center gap-3 rounded-lg border px-3 py-3 text-left transition ${manual ? "hover:border-[#40D6C3]/60" : "cursor-not-allowed opacity-60"}`}
              style={{ borderColor: humidifierOn ? `${C.warn}77` : C.border, background: humidifierOn ? `${C.warn}12` : C.base }}>
              <Wind size={18} style={{ color: humidifierOn ? C.warn : "#56708C" }} />
              <span className="flex-1 text-sm text-[#F4F7FA]">Humidifier / Mister</span>
              <span className="text-[11px] font-semibold tracking-widest" style={{ fontFamily: MONO, color: humidifierOn ? C.warn : "#56708C" }}>
                {humidifierOn ? "ENERGIZED" : "OFF"}
              </span>
              <span className="relative h-5 w-9 rounded-full border border-[#28415C] bg-[#101B2A]">
                <span className="absolute top-0.5 h-3.5 w-3.5 rounded-full transition-all" style={{ left: humidifierOn ? 18 : 2, background: humidifierOn ? C.warn : "#56708C" }} />
              </span>
            </button>
          </div>
        </Card>
      </div>
    </div>
  );
}


'@
    $content = $content.Substring(0, $climateStart) + $newClimate + $content.Substring($climateEnd)
}

$digitalLogbookComponent = @'
function DigitalLogbookCard() {
  const [events, setEvents] = useState<any[]>([]);
  const [noteInput, setNoteInput] = useState("");
  const [savingNote, setSavingNote] = useState(false);

  const loadEvents = async () => {
    try {
      const res = await fetch(EVENTS_URL, { cache: "no-store" });
      if (!res.ok) return;
      const raw = await res.json();
      if (!raw || typeof raw !== "object") return;
      const list = Object.values(raw as Record<string, any>)
        .filter((e) => e && e.ts)
        .sort((a, b) => Number(b.ts) - Number(a.ts));
      setEvents(list);
    } catch {}
  };

  useEffect(() => {
    loadEvents();
    const id = setInterval(loadEvents, 10000);
    return () => clearInterval(id);
  }, []);

  const addOperatorNote = async () => {
    const txt = noteInput.trim();
    if (!txt) return;
    setSavingNote(true);
    try {
      await fetch(EVENTS_URL, {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({
          ts: Math.floor(Date.now() / 1000),
          device: "NOTE",
          action: txt,
          source: "OPERATOR",
          durationSec: 0,
        }),
      });
      setNoteInput("");
      await loadEvents();
    } finally {
      setSavingNote(false);
    }
  };

  const todayStr = new Date().toLocaleDateString("en-CA");
  const todayEvents = events.filter((e) => new Date(Number(e.ts) * 1000).toLocaleDateString("en-CA") === todayStr);

  const sumSec = (filterFn: (e: any) => boolean) =>
    todayEvents.filter(filterFn).reduce((acc, e) => acc + (Number(e.durationSec) || 0), 0);

  const fmtHrsMins = (sec: number) => {
    const m = Math.floor(sec / 60);
    const h = Math.floor(m / 60);
    const remM = m % 60;
    return h > 0 ? `${h}h ${remM}m` : `${remM}m ${sec % 60}s`;
  };

  const humidSecToday = sumSec((e) => e.device === "HUMIDIFIER");
  const acHeatSecToday = sumSec((e) => e.device === "AC" && String(e.action).includes("HEAT"));
  const acCoolSecToday = sumSec((e) => e.device === "AC" && String(e.action).includes("COOL"));

  return (
    <Card>
      <div className="flex flex-wrap items-center justify-between gap-2">
        <div>
          <Label>Digital Activity & Runtime Logbook</Label>
          <p className="mt-1 text-xs text-[#A9BBCD]">
            Replaces manual paper logbook: records every AUX AC & Humidifier switch, setpoint step, and runtime duration.
          </p>
        </div>
        <span className="rounded border border-[#28415C] bg-[#101B2A] px-2.5 py-1 text-[11px] text-[#40D6C3]" style={{ fontFamily: MONO }}>
          TODAY&apos;S RUNTIMES
        </span>
      </div>

      <div className="mt-4 grid grid-cols-1 gap-3 sm:grid-cols-3">
        <div className="rounded-lg border border-[#28415C] bg-[#101B2A] p-3">
          <div className="text-[11px] text-[#A9BBCD]">AC Heating Today</div>
          <div className="mt-1 text-lg font-semibold text-[#F39C12]" style={{ fontFamily: MONO }}>{fmtHrsMins(acHeatSecToday)}</div>
        </div>
        <div className="rounded-lg border border-[#28415C] bg-[#101B2A] p-3">
          <div className="text-[11px] text-[#A9BBCD]">AC Cooling Today</div>
          <div className="mt-1 text-lg font-semibold text-[#8FE9F5]" style={{ fontFamily: MONO }}>{fmtHrsMins(acCoolSecToday)}</div>
        </div>
        <div className="rounded-lg border border-[#28415C] bg-[#101B2A] p-3">
          <div className="text-[11px] text-[#A9BBCD]">Humidifier / Mister Today</div>
          <div className="mt-1 text-lg font-semibold text-[#40D6C3]" style={{ fontFamily: MONO }}>{fmtHrsMins(humidSecToday)}</div>
        </div>
      </div>

      <div className="mt-4 flex gap-2">
        <input
          type="text"
          value={noteInput}
          onChange={(e) => setNoteInput(e.target.value)}
          onKeyDown={(e) => e.key === "Enter" && addOperatorNote()}
          placeholder="Add operator logbook note (e.g., Flight activity good, Opened door 10 mins)..."
          className="flex-1 rounded-lg border border-[#28415C] bg-[#101B2A] px-3 py-2 text-xs text-[#F4F7FA] placeholder-[#56708C] focus:border-[#40D6C3] focus:outline-none"
        />
        <button
          onClick={addOperatorNote}
          disabled={savingNote || !noteInput.trim()}
          className="rounded-lg bg-[#40D6C3] px-4 py-2 text-xs font-semibold text-[#101B2A] transition hover:brightness-110 disabled:opacity-50"
        >
          {savingNote ? "Saving..." : "Log Note"}
        </button>
      </div>

      <div className="mt-4 max-h-64 space-y-2 overflow-y-auto pr-1">
        {events.length === 0 ? (
          <p className="py-4 text-center text-xs text-[#A9BBCD]">No activity events recorded yet. Events appear automatically when AC or Humidifier switches.</p>
        ) : (
          events.slice(0, 40).map((ev, idx) => {
            const d = new Date(Number(ev.ts) * 1000);
            const timeLabel = `${d.toLocaleDateString("en-CA")} ${d.toLocaleTimeString("en-GB", { hour: "2-digit", minute: "2-digit" })}`;
            const badgeColor = ev.device === "AC" ? C.teal : ev.device === "HUMIDIFIER" ? C.warn : C.muted;
            return (
              <div key={idx} className="flex flex-wrap items-center justify-between gap-2 rounded-lg border border-[#28415C]/70 bg-[#101B2A]/80 px-3 py-2 text-xs">
                <div className="flex items-center gap-2.5">
                  <span className="text-[#A9BBCD]" style={{ fontFamily: MONO }}>{timeLabel}</span>
                  <span className="rounded px-1.5 py-0.5 text-[10px] font-semibold" style={{ fontFamily: MONO, background: `${badgeColor}20`, color: badgeColor }}>
                    {ev.device}
                  </span>
                  <span className="text-[#F4F7FA]">{ev.action}</span>
                </div>
                <span className="text-[10px] text-[#A9BBCD]" style={{ fontFamily: MONO }}>[{ev.source}]</span>
              </div>
            );
          })
        )}
      </div>
    </Card>
  );
}

'@

if ($content -notmatch "function DigitalLogbookCard") {
    $trendsIdx = $content.IndexOf("function Trends({ s }")
    if ($trendsIdx -gt 0) { $content = $content.Insert($trendsIdx, $digitalLogbookComponent) }
    $histCardAnchor = "<Label>Historical Climate Reports (CSV / Excel)</Label>"
    $histCardIdx = $content.IndexOf($histCardAnchor)
    if ($histCardIdx -gt 0) {
        $cardTagIdx = $content.LastIndexOf("<Card>", $histCardIdx)
        if ($cardTagIdx -gt 0) { $content = $content.Insert($cardTagIdx, "<DigitalLogbookCard />`r`n      ") }
    }
}

$oldDispatch = @'
            heater: next.relays.heat,
            cooler: next.relays.cool,
            fan: next.relays.fan,
            updatedAt: Math.floor(Date.now() / 1000),
'@
$newDispatch = @'
            acPower: next.relays.acPower ?? (next.relays.heat || next.relays.cool),
            acMode: next.relays.acMode ?? (next.relays.cool ? "COOL" : "HEAT"),
            acSetTemp: next.relays.acSetTemp ?? Math.round(next.target),
            humidifier: next.relays.humidifier ?? next.relays.fan,
            heater: next.relays.heat,
            cooler: next.relays.cool,
            fan: next.relays.fan,
            updatedAt: Math.floor(Date.now() / 1000),
'@
if ($content.Contains($oldDispatch)) { $content = $content.Replace($oldDispatch, $newDispatch) }

$oldRelays = @'
          const relays: Relays = holdLocalControl
            ? p.relays
            : {
                fan: data.fanStatus === "RUNNING" || data.fanStatus === true,
                heat: data.heaterStatus === "RUNNING" || data.heaterStatus === true,
                cool: data.coolerStatus === "RUNNING" || data.coolerStatus === true,
              };
'@
$newRelays = @'
          const relays: Relays = holdLocalControl
            ? p.relays
            : {
                fan: data.humidifierStatus === "RUNNING" || data.fanStatus === "RUNNING" || data.fanStatus === true,
                heat: data.heaterStatus === "RUNNING" || data.heaterStatus === true,
                cool: data.coolerStatus === "RUNNING" || data.coolerStatus === true,
                acPower: typeof data.acPower === "boolean" ? data.acPower : (data.heaterStatus === "RUNNING" || data.coolerStatus === "RUNNING"),
                acMode: data.acMode === "COOL" ? "COOL" : "HEAT",
                acSetTemp: typeof data.acSetTemp === "number" ? data.acSetTemp : Math.round(target),
                humidifier: data.humidifierStatus === "RUNNING" || data.fanStatus === "RUNNING",
              };
'@
if ($content.Contains($oldRelays)) { $content = $content.Replace($oldRelays, $newRelays) }

[System.IO.File]::WriteAllText((Resolve-Path $file), $content, [System.Text.UTF8Encoding]::new($false))
Write-Host "Patched src\App.tsx cleanly!" -ForegroundColor Green