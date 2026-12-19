<?php
date_default_timezone_set('Europe/Warsaw');

$logFile = __DIR__ . '/battery_log.json';
$log = [];
if (file_exists($logFile)) {
    $decoded = json_decode((string)@file_get_contents($logFile), true);
    if (is_array($decoded)) {
        $log = $decoded;
    }
}

$prediction = ['valid' => false];
if (count($log) >= 2) {
    $count = count($log);
    $cycleStart = 0;
    for ($i = $count - 1; $i >= 1; $i--) {
        if (($log[$i]['v'] - $log[$i - 1]['v']) > 0.15) {
            $cycleStart = $i;
            break;
        }
    }
    $cycle = array_slice($log, $cycleStart);
    $latestTs = (int)end($cycle)['ts'];
    $cycle = array_values(array_filter($cycle, fn($p) => ((int)$p['ts']) >= ($latestTs - 48 * 3600)));

    if (count($cycle) >= 2) {
        $t0 = (int)$cycle[0]['ts'];
        if (((int)end($cycle)['ts'] - $t0) >= 1800) {
            $n = count($cycle);
            $sumX = 0.0; $sumY = 0.0; $sumXY = 0.0; $sumXX = 0.0;
            foreach ($cycle as $pt) {
                $x = ((int)$pt['ts'] - $t0) / 3600.0;
                $y = (float)$pt['v'];
                $sumX += $x;
                $sumY += $y;
                $sumXY += $x * $y;
                $sumXX += $x * $x;
            }
            $denom = ($n * $sumXX) - ($sumX * $sumX);
            if (abs($denom) > 1e-9) {
                $slope = ($n * $sumXY - $sumX * $sumY) / $denom;
                if ($slope < -0.0005) {
                    $currentV = (float)end($cycle)['v'];
                    $hoursLeft = min(2000.0, max(0.0, ($currentV - 3.30) / abs($slope)));
                    $prediction = [
                        'valid'      => true,
                        'hours_left' => $hoursLeft,
                        'mv_per_hr'  => abs($slope) * 1000.0,
                        'charge_ts'  => time() + (int)round($hoursLeft * 3600),
                    ];
                }
            }
        }
    }
}

$latest = !empty($log) ? end($log) : null;
?>
<!DOCTYPE html>
<html lang="pl">
<head>
    <meta charset="UTF-8">
    <meta name="viewport" content="width=device-width, initial-scale=1.0">
    <title>LilyGo T5 — Statystyki Baterii</title>
    <script src="https://cdn.jsdelivr.net/npm/chart.js"></script>
    <style>
        * { box-sizing: border-box; margin: 0; padding: 0; font-family: Arial, sans-serif; }
        body { background: #f4f4f9; color: #222; padding: 24px; }
        .wrap { max-width: 1200px; margin: 0 auto; }
        h1 { margin-bottom: 16px; font-size: 1.6rem; }
        .cards { display: grid; grid-template-columns: repeat(auto-fit, minmax(200px, 1fr)); gap: 14px; margin-bottom: 20px; }
        .card { background: #fff; border-radius: 10px; padding: 16px; box-shadow: 0 2px 8px rgba(0,0,0,0.08); }
        .card .label { font-size: 0.85rem; color: #666; margin-bottom: 6px; }
        .card .val { font-size: 1.5rem; font-weight: bold; }
        .card .sub { font-size: 0.85rem; color: #777; margin-top: 4px; }
        .panel { background: #fff; border-radius: 10px; padding: 20px; box-shadow: 0 2px 8px rgba(0,0,0,0.08); margin-bottom: 20px; }
        .chart-box { height: 420px; }
        table { width: 100%; border-collapse: collapse; margin-top: 10px; }
        th, td { border: 1px solid #e0e0e0; padding: 8px 10px; text-align: center; font-size: 0.92rem; }
        th { background: #333; color: #fff; }
        .table-wrap { max-height: 360px; overflow-y: auto; }
    </style>
</head>
<body>
<div class="wrap">
    <h1>LilyGo T5 4.7" — Telemetria Baterii</h1>
    <div class="cards">
        <div class="card">
            <div class="label">Aktualne napięcie</div>
            <div class="val"><?= $latest ? sprintf('%.3f V', $latest['v']) : 'Brak' ?></div>
            <div class="sub"><?= $latest ? ($latest['soc'] . '%') : '-' ?></div>
        </div>
        <div class="card">
            <div class="label">Prognoza rozładowania (3.30V)</div>
            <div class="val">
                <?php if ($prediction['valid']): ?>
                    <?= $prediction['hours_left'] >= 48 ? sprintf('~%.1f dni', $prediction['hours_left'] / 24.0) : sprintf('~%.0f h', $prediction['hours_left']) ?>
                <?php else: ?>
                    Zbieranie danych...
                <?php endif; ?>
            </div>
            <div class="sub"><?= $prediction['valid'] ? ('ok. ' . date('Y-m-d H:i', $prediction['charge_ts'])) : 'Wymagane min. 2 pomiary >= 30 min' ?></div>
        </div>
        <div class="card">
            <div class="label">Tempo rozładowania</div>
            <div class="val"><?= $prediction['valid'] ? sprintf('%.2f mV/h', $prediction['mv_per_hr']) : '-' ?></div>
            <div class="sub">Ostatni cykl</div>
        </div>
        <div class="card">
            <div class="label">WiFi / Błyski</div>
            <div class="val"><?= $latest && $latest['rssi'] !== null ? ($latest['rssi'] . ' dBm') : '-' ?></div>
            <div class="sub">Błyski: <?= $latest && $latest['blinks'] !== null ? (int)$latest['blinks'] : 0 ?></div>
        </div>
    </div>

    <div class="panel">
        <div class="chart-box">
            <canvas id="batChart"></canvas>
        </div>
    </div>

    <div class="panel">
        <h2>Ostatnie pomiary</h2>
        <div class="table-wrap">
            <table>
                <thead>
                    <tr>
                        <th>Czas</th>
                        <th>Napięcie (V)</th>
                        <th>Naładowanie (%)</th>
                        <th>WiFi (dBm)</th>
                        <th>Błyski</th>
                    </tr>
                </thead>
                <tbody id="logBody"></tbody>
            </table>
        </div>
    </div>
</div>

<script>
const logData = <?= json_encode($log, JSON_UNESCAPED_SLASHES) ?>;

const labels = logData.map(item => new Date(item.ts * 1000).toLocaleString());
const voltages = logData.map(item => item.v);
const socs = logData.map(item => item.soc);

new Chart(document.getElementById('batChart').getContext('2d'), {
    type: 'line',
    data: {
        labels,
        datasets: [
            {
                label: 'Napięcie (V)',
                data: voltages,
                borderColor: '#111',
                backgroundColor: 'rgba(17,17,17,0.08)',
                yAxisID: 'yV',
                tension: 0.2,
                fill: true,
            },
            {
                label: 'SoC (%)',
                data: socs,
                borderColor: '#007bff',
                backgroundColor: 'rgba(0,123,255,0.08)',
                yAxisID: 'yPct',
                tension: 0.2,
                fill: false,
            }
        ]
    },
    options: {
        responsive: true,
        maintainAspectRatio: false,
        scales: {
            yV: { type: 'linear', position: 'left', min: 3.2, max: 4.3, title: { display: true, text: 'Napięcie (V)' } },
            yPct: { type: 'linear', position: 'right', min: 0, max: 100, grid: { drawOnChartArea: false }, title: { display: true, text: 'SoC (%)' } }
        }
    }
});

const tbody = document.getElementById('logBody');
[...logData].reverse().slice(0, 100).forEach(item => {
    const tr = document.createElement('tr');
    tr.innerHTML = `<td>${new Date(item.ts * 1000).toLocaleString()}</td><td>${item.v}</td><td>${item.soc}%</td><td>${item.rssi ?? '-'}</td><td>${item.blinks ?? 0}</td>`;
    tbody.appendChild(tr);
});
</script>
</body>
</html>
