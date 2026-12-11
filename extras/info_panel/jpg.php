<?php

while (ob_get_level()) ob_end_clean();
ini_set('zlib.output_compression', 'Off');

// 1. SETTINGS & SETUP
date_default_timezone_set('Europe/Warsaw');

$width  = 960;
$height = 540;
$font_path = __DIR__ . '/arial.ttf';
$font_path_bold = file_exists(__DIR__ . '/arialbd.ttf') ? __DIR__ . '/arialbd.ttf' : $font_path;

$ics_url = 'https://calendar.google.com/calendar/ical/<your_calendar_id>/public/basic.ics';
$vikunja_url = 'https://<your_vikunja_url>/api/v1/tasks?filter=done%20%3D%20false&sort_by=due_date&order_by=asc&per_page=50';
$vikunja_token = '<your_vikunja_token>';

$mode   = (($_GET['mode'] ?? 'agenda') === 'stats') ? 'stats' : 'agenda';
$batV   = isset($_GET['bat']) && is_numeric($_GET['bat']) ? (float)$_GET['bat'] : null;
$rssi   = isset($_GET['rssi']) && is_numeric($_GET['rssi']) ? (int)$_GET['rssi'] : null;
$blinks = isset($_GET['blinks']) && is_numeric($_GET['blinks']) ? (int)$_GET['blinks'] : null;
$dryRun = !empty($_GET['dry']);

// --- TRANSLATION ARRAYS (POLISH) ---
$pl_days = [
    'Monday'    => 'Poniedziałek',
    'Tuesday'   => 'Wtorek',
    'Wednesday' => 'Środa',
    'Thursday'  => 'Czwartek',
    'Friday'    => 'Piątek',
    'Saturday'  => 'Sobota',
    'Sunday'    => 'Niedziela'
];

$pl_months = [
    1 => 'Styczeń', 2 => 'Luty', 3 => 'Marzec', 4 => 'Kwiecień',
    5 => 'Maj', 6 => 'Czerwiec', 7 => 'Lipiec', 8 => 'Sierpień',
    9 => 'Wrzesień', 10 => 'Październik', 11 => 'Listopad', 12 => 'Grudzień'
];

// --- BATTERY HELPERS ---
function voltageToSoC(float $v): float {
    if ($v >= 4.20) return 1.0;
    if ($v <= 3.20) return 0.0;

    $p = 2836.9625 * pow($v, 4)
       - 43987.4889 * pow($v, 3)
       + 255233.8134 * pow($v, 2)
       - 656689.7123 * $v
       + 632041.7303;

    $p /= 100.0;
    if ($p > 1.0) $p = 1.0;
    if ($p < 0.0) $p = 0.0;
    return $p;
}

function computeBatteryPrediction(array $log): array {
    if (empty($log)) {
        return ['valid' => false, 'cycle_points' => []];
    }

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
        $span = (int)end($cycle)['ts'] - $t0;
        if ($span >= 1800) {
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
                    $hoursLeft = max(0.0, ($currentV - 3.30) / abs($slope));
                    $hoursLeft = min(2000.0, $hoursLeft);
                    return [
                        'valid'        => true,
                        'hours_left'   => $hoursLeft,
                        'mv_per_hr'    => abs($slope) * 1000.0,
                        'charge_ts'    => time() + (int)round($hoursLeft * 3600),
                        'cycle_points' => $cycle,
                    ];
                }
            }
        }
    }

    return ['valid' => false, 'cycle_points' => $cycle];
}

// --- BATTERY TELEMETRY LOGGING ---
$logFile = __DIR__ . '/battery_log.json';
$batteryLog = [];
if (file_exists($logFile)) {
    $decoded = json_decode((string)@file_get_contents($logFile), true);
    if (is_array($decoded)) {
        $batteryLog = $decoded;
    }
}

if (!$dryRun && $batV !== null && $batV > 2.5 && $batV < 5.0) {
    $lastTs = !empty($batteryLog) ? (int)(end($batteryLog)['ts'] ?? 0) : 0;
    if ($mode === 'agenda' || empty($batteryLog) || (time() - $lastTs) >= 60) {
        $batteryLog[] = [
            'ts'     => time(),
            'v'      => round($batV, 3),
            'soc'    => round(voltageToSoC($batV) * 100.0, 1),
            'rssi'   => $rssi,
            'blinks' => $blinks,
        ];
        if (count($batteryLog) > 1000) {
            $batteryLog = array_slice($batteryLog, -1000);
        }
        @file_put_contents($logFile, json_encode($batteryLog), LOCK_EX);
    }
}

$tzWarsaw = new DateTimeZone('Europe/Warsaw');
$now = new DateTime('now', $tzWarsaw);
$nowTs = $now->getTimestamp();

// --- HELPER: WORD WRAP (MAX LINES + ELLIPSIS) ---
function wrapTextLines(string $text, int $fontSize, string $fontPath, int $maxWidth, int $maxLines = 2): array {
    $text = trim(preg_replace('/\s+/', ' ', $text));
    if ($text === '') return [''];

    $words = explode(' ', $text);
    $lines = [];
    $currentLine = '';
    $wordCount = count($words);

    for ($i = 0; $i < $wordCount; $i++) {
        $word = $words[$i];
        $candidate = ($currentLine === '') ? $word : ($currentLine . ' ' . $word);
        $bbox = imagettfbbox($fontSize, 0, $fontPath, $candidate);
        $lineWidth = abs($bbox[2] - $bbox[0]);

        if ($lineWidth <= $maxWidth) {
            $currentLine = $candidate;
        } else {
            if (count($lines) + 1 < $maxLines) {
                if ($currentLine !== '') {
                    $lines[] = $currentLine;
                    $currentLine = $word;
                    $wbox = imagettfbbox($fontSize, 0, $fontPath, $currentLine);
                    if (abs($wbox[2] - $wbox[0]) > $maxWidth) {
                        $len = mb_strlen($currentLine);
                        while ($len > 1) {
                            $try = mb_substr($currentLine, 0, $len) . '...';
                            $tbox = imagettfbbox($fontSize, 0, $fontPath, $try);
                            if (abs($tbox[2] - $tbox[0]) <= $maxWidth) {
                                $currentLine = $try;
                                break;
                            }
                            $len--;
                        }
                    }
                } else {
                    $len = mb_strlen($word);
                    $fit = $word;
                    while ($len > 1) {
                        $try = mb_substr($word, 0, $len);
                        $tbox = imagettfbbox($fontSize, 0, $fontPath, $try);
                        if (abs($tbox[2] - $tbox[0]) <= $maxWidth) {
                            $fit = $try;
                            break;
                        }
                        $len--;
                    }
                    $lines[] = $fit;
                    $currentLine = mb_substr($word, mb_strlen($fit));
                }
            } else {
                $rest = $candidate;
                $len = mb_strlen($rest);
                while ($len > 1) {
                    $try = rtrim(mb_substr($rest, 0, $len)) . '...';
                    $tbox = imagettfbbox($fontSize, 0, $fontPath, $try);
                    if (abs($tbox[2] - $tbox[0]) <= $maxWidth) {
                        $currentLine = $try;
                        break;
                    }
                    $len--;
                }
                if ($len <= 1) {
                    $currentLine = '...';
                }
                break;
            }
        }
    }

    if ($currentLine !== '' && count($lines) < $maxLines) {
        $bbox = imagettfbbox($fontSize, 0, $fontPath, $currentLine);
        if (abs($bbox[2] - $bbox[0]) > $maxWidth) {
            $len = mb_strlen($currentLine);
            while ($len > 1) {
                $try = rtrim(mb_substr($currentLine, 0, $len)) . '...';
                $tbox = imagettfbbox($fontSize, 0, $fontPath, $try);
                if (abs($tbox[2] - $tbox[0]) <= $maxWidth) {
                    $currentLine = $try;
                    break;
                }
                $len--;
            }
        }
        $lines[] = $currentLine;
    }

    return $lines;
}

// 2. RENDER IMAGE
$image = imagecreatetruecolor($width, $height);

$white            = imagecolorallocate($image, 255, 255, 255);
$pure_black       = imagecolorallocate($image, 0, 0, 0);
$black            = imagecolorallocate($image, 20, 20, 20);
$ui_dark          = imagecolorallocate($image, 70, 70, 70);
$ui_mid           = imagecolorallocate($image, 150, 150, 150);
$pill_gray        = imagecolorallocate($image, 232, 232, 232);
$pill_overdue     = imagecolorallocate($image, 208, 208, 208);
$pill_border      = imagecolorallocate($image, 110, 110, 110);
$today_gray       = imagecolorallocate($image, 150, 150, 150);
$event_day_gray   = imagecolorallocate($image, 212, 212, 212);
$event_day_border = imagecolorallocate($image, 165, 165, 165);
$grid_gray        = imagecolorallocate($image, 215, 215, 215);
$dark_gray        = imagecolorallocate($image, 100, 100, 100);

imagefill($image, 0, 0, $white);
$blink_boxes = [];

if ($mode === 'stats') {
    $pred = computeBatteryPrediction($batteryLog);
    $latest = !empty($batteryLog) ? end($batteryLog) : null;

    $latestV    = $batV ?? ($latest['v'] ?? null);
    $latestSoc  = ($latestV !== null) ? round(voltageToSoC((float)$latestV) * 100.0, 0) : null;
    $latestRssi = $rssi ?? ($latest['rssi'] ?? null);
    $latestBlnk = $blinks ?? ($latest['blinks'] ?? 0);

    imagettftext($image, 26, 0, 24, 46, $ui_dark, $font_path_bold, "Status urządzenia");
    $updText = "Aktualizacja: " . $now->format('d.m H:i');
    $updBox = imagettfbbox(15, 0, $font_path, $updText);
    $updW = abs($updBox[2] - $updBox[0]);
    imagettftext($image, 15, 0, $width - 24 - $updW, 44, $dark_gray, $font_path, $updText);
    imageline($image, 24, 64, $width - 24, 64, $ui_mid);

    $cardW = 216;
    $cardH = 104;
    $cardGap = 16;
    $cardY = 78;

    $cards = [];

    $c1Main = ($latestV !== null) ? sprintf('%.2f V', $latestV) : 'Brak danych';
    $c1Sub  = ($latestSoc !== null) ? sprintf('%d%%', (int)$latestSoc) : '-';
    $cards[] = ['title' => 'Bateria', 'main' => $c1Main, 'sub' => $c1Sub];

    if ($pred['valid']) {
        $hrs = $pred['hours_left'];
        $c2Main = ($hrs >= 48.0) ? sprintf('~%.1f dni', $hrs / 24.0) : sprintf('~%.0f h', $hrs);
        $c2Sub  = 'ok. ' . date('d.m H:i', $pred['charge_ts']);
    } else {
        $c2Main = 'Zbieranie...';
        $c2Sub  = 'min. 2 pomiary';
    }
    $cards[] = ['title' => 'Prognoza (3.30V)', 'main' => $c2Main, 'sub' => $c2Sub];

    if ($latestRssi !== null) {
        $c3Main = $latestRssi . ' dBm';
        if ($latestRssi >= -60) $c3Sub = 'Świetny';
        elseif ($latestRssi >= -75) $c3Sub = 'Dobry';
        else $c3Sub = 'Słaby';
    } else {
        $c3Main = '-';
        $c3Sub  = 'Brak danych';
    }
    $cards[] = ['title' => 'WiFi', 'main' => $c3Main, 'sub' => $c3Sub];

    if ($pred['valid']) {
        $c4Main = sprintf('%.1f mV/h', $pred['mv_per_hr']);
    } else {
        $c4Main = 'Brak danych';
    }
    $c4Sub = 'Błyski: ' . (int)$latestBlnk;
    $cards[] = ['title' => 'Zużycie', 'main' => $c4Main, 'sub' => $c4Sub];

    foreach ($cards as $idx => $card) {
        $cx = 24 + $idx * ($cardW + $cardGap);
        imagefilledrectangle($image, $cx, $cardY, $cx + $cardW, $cardY + 28, $pill_gray);
        imagerectangle($image, $cx, $cardY, $cx + $cardW, $cardY + $cardH, $ui_mid);
        imageline($image, $cx, $cardY + 28, $cx + $cardW, $cardY + 28, $ui_mid);
        imagettftext($image, 13, 0, $cx + 12, $cardY + 20, $ui_dark, $font_path_bold, $card['title']);
        imagettftext($image, 22, 0, $cx + 12, $cardY + 64, $black, $font_path_bold, $card['main']);
        imagettftext($image, 14, 0, $cx + 12, $cardY + 92, $dark_gray, $font_path, $card['sub']);
    }

    $chartX1 = 80;
    $chartY1 = 210;
    $chartX2 = 932;
    $chartY2 = 476;
    $chartW  = $chartX2 - $chartX1;
    $chartH  = $chartY2 - $chartY1;

    imagerectangle($image, $chartX1, $chartY1, $chartX2, $chartY2, $ui_mid);

    $vMin = 3.30;
    $vMax = 4.20;
    $yTicks = [4.20, 3.90, 3.60, 3.30];
    foreach ($yTicks as $vt) {
        $py = (int)round($chartY2 - (($vt - $vMin) / ($vMax - $vMin)) * $chartH);
        if ($py > $chartY1 && $py < $chartY2) {
            imageline($image, $chartX1, $py, $chartX2, $py, $grid_gray);
        }
        imagettftext($image, 12, 0, 24, $py + 5, $dark_gray, $font_path, sprintf('%.1fV', $vt));
    }

    $cutoffTs = $nowTs - (72 * 3600);
    $plotPoints = array_values(array_filter($batteryLog, fn($p) => ((int)$p['ts']) >= $cutoffTs));
    if (count($plotPoints) < 2 && count($batteryLog) >= 2) {
        $plotPoints = $batteryLog;
    }

    if (count($plotPoints) >= 2) {
        $tMin = (int)$plotPoints[0]['ts'];
        $tMax = (int)end($plotPoints)['ts'];
        $tSpan = max(1, $tMax - $tMin);

        $coords = [];
        foreach ($plotPoints as $pt) {
            $px = (int)round($chartX1 + (((int)$pt['ts'] - $tMin) / $tSpan) * $chartW);
            $vClamped = max($vMin, min($vMax, (float)$pt['v']));
            $py = (int)round($chartY2 - (($vClamped - $vMin) / ($vMax - $vMin)) * $chartH);
            $coords[] = [$px, $py];
        }

        imagesetthickness($image, 3);
        for ($i = 1; $i < count($coords); $i++) {
            imageline($image, $coords[$i - 1][0], $coords[$i - 1][1], $coords[$i][0], $coords[$i][1], $black);
        }
        imagesetthickness($image, 1);

        foreach ($coords as $pt) {
            imagefilledellipse($image, $pt[0], $pt[1], 7, 7, $black);
        }

        imagettftext($image, 12, 0, $chartX1, $chartY2 + 20, $dark_gray, $font_path, date('d.m H:i', $tMin));
        $midLabel = date('d.m H:i', (int)(($tMin + $tMax) / 2));
        $midBox = imagettfbbox(12, 0, $font_path, $midLabel);
        imagettftext($image, 12, 0, $chartX1 + (int)($chartW / 2) - (int)(abs($midBox[2] - $midBox[0]) / 2), $chartY2 + 20, $dark_gray, $font_path, $midLabel);
        $endLabel = date('d.m H:i', $tMax);
        $endBox = imagettfbbox(12, 0, $font_path, $endLabel);
        imagettftext($image, 12, 0, $chartX2 - abs($endBox[2] - $endBox[0]), $chartY2 + 20, $dark_gray, $font_path, $endLabel);
    } else {
        $msg = "Za mało danych do wykresu (pojawią się po kolejnych synchronizacjach).";
        $mbox = imagettfbbox(14, 0, $font_path, $msg);
        $mw = abs($mbox[2] - $mbox[0]);
        imagettftext($image, 14, 0, $chartX1 + (int)(($chartW - $mw) / 2), $chartY1 + (int)($chartH / 2), $dark_gray, $font_path, $msg);
    }

    imagettftext($image, 14, 0, 24, 526, $dark_gray, $font_path, "Naciśnij S1, aby wrócić do agendy");
} else {
    $items = [];
    $calendar_days_map = [];

    $ics_ctx = stream_context_create(['http' => ['timeout' => 10]]);
    $ics_data = @file_get_contents($ics_url, false, $ics_ctx);

    if ($ics_data) {
        $ics_data = str_replace(["\r\n", "\r"], "\n", $ics_data);
        $ics_data = preg_replace("/\n[ \t]/", '', $ics_data);
        preg_match_all('/BEGIN:VEVENT(.*?)END:VEVENT/s', $ics_data, $matches);

        foreach ($matches[1] as $event_data) {
            preg_match('/DTSTART(?:;[^:]+)?:(.*)/', $event_data, $start_match);
            preg_match('/SUMMARY:(.+)/', $event_data, $summary_match);

            if (!empty($start_match[1]) && !empty($summary_match[1])) {
                $raw_time = trim($start_match[1]);
                $summary  = trim($summary_match[1]);

                try {
                    $dt = new DateTime($raw_time);
                    $dt->setTimezone($tzWarsaw);
                    if ($dt >= $now) {
                        $items[] = [
                            'type'      => 'event',
                            'timestamp' => $dt->getTimestamp(),
                            'date_obj'  => $dt,
                            'title'     => stripslashes($summary),
                            'priority'  => 0,
                            'overdue'   => false,
                            'blink'     => false,
                        ];
                        $calendar_days_map[$dt->format('Y-m-d')] = true;
                    }
                } catch (Exception $e) {
                    continue;
                }
            }
        }
    }

    $vik_ctx = stream_context_create([
        'http' => [
            'method'  => 'GET',
            'header'  => "Authorization: Bearer {$vikunja_token}\r\nAccept: application/json\r\n",
            'timeout' => 10,
        ]
    ]);
    $vik_raw = @file_get_contents($vikunja_url, false, $vik_ctx);
    $vik_tasks = $vik_raw ? json_decode($vik_raw, true) : [];

    $overdueCount = 0;
    $upcomingTodoCount = 0;

    if (is_array($vik_tasks)) {
        foreach ($vik_tasks as $t) {
            if (!is_array($t)) continue;
            if (!empty($t['done'])) continue;
            if (empty($t['due_date']) || str_starts_with($t['due_date'], '0001-01-01')) continue;

            $priority = (int)($t['priority'] ?? 0);
            if ($priority <= 1) continue;

            try {
                $dt = new DateTime($t['due_date']);
                $dt->setTimezone($tzWarsaw);
            } catch (Exception $e) {
                continue;
            }

            $ts = $dt->getTimestamp();
            $isOverdue = ($ts < $nowTs);
            $within24h = (!$isOverdue && ($ts - $nowTs) <= 86400);
            $shouldBlink = ($isOverdue && $priority > 2) || ($within24h && $priority > 3);

            if ($isOverdue) {
                $overdueCount++;
            } else {
                $upcomingTodoCount++;
            }

            $items[] = [
                'type'      => 'todo',
                'timestamp' => $ts,
                'date_obj'  => $dt,
                'title'     => trim((string)($t['title'] ?? '')),
                'priority'  => $priority,
                'overdue'   => $isOverdue,
                'blink'     => $shouldBlink,
            ];
            $calendar_days_map[$dt->format('Y-m-d')] = true;
        }
    }

    usort($items, fn($a, $b) => $a['timestamp'] <=> $b['timestamp']);

    $col_split_x = 648;
    imageline($image, $col_split_x, 14, $col_split_x, $height - 14, $ui_mid);

    $y = 14;
    $prev_label = '';
    $todayMidnight = new DateTime($now->format('Y-m-d') . ' 00:00:00', $tzWarsaw);

    if (empty($items)) {
        imagettftext($image, 21, 0, 24, $y + 34, $dark_gray, $font_path, "Brak nadchodzących wydarzeń i zadań.");
    } else {
        foreach ($items as $item) {
            /** @var DateTime $dt */
            $dt = $item['date_obj'];
            $itemMidnight = new DateTime($dt->format('Y-m-d') . ' 00:00:00', $tzWarsaw);
            $daysDiff = (int)$todayMidnight->diff($itemMidnight)->format('%r%a');

            if ($item['overdue']) {
                $label_text = "ZALEGŁE";
            } elseif ($daysDiff === 0) {
                $label_text = $dt->format('d.m') . ", dziś";
            } elseif ($daysDiff === 1) {
                $label_text = $dt->format('d.m') . ", jutro";
            } elseif ($daysDiff === 2) {
                $label_text = $dt->format('d.m') . ", pojutrze";
            } else {
                $label_text = $dt->format('d.m') . ", za " . $daysDiff . " dni";
            }

            $need_header = ($label_text !== $prev_label);

            $fontSize = 21;
            $lineHeight = 28;
            if ($item['type'] === 'todo') {
                $lines = wrapTextLines($item['title'], $fontSize, $font_path, 510, 2);
            } else {
                $lines = wrapTextLines($item['title'], $fontSize, $font_path, 538, 2);
            }

            $rowHeight = count($lines) * $lineHeight + 10;
            $neededHeight = $rowHeight + ($need_header ? 38 : 0);

            if ($y + $neededHeight > $height - 12) {
                break;
            }

            if ($need_header) {
                $pillFill = $item['overdue'] ? $pill_overdue : $pill_gray;
                imagefilledrectangle($image, 20, $y, 280, $y + 30, $pillFill);
                if ($item['overdue']) imagesetthickness($image, 2);
                imagerectangle($image, 20, $y, 280, $y + 30, $pill_border);
                imagesetthickness($image, 1);
                imagettftext($image, 16, 0, 30, $y + 22, $pure_black, $font_path_bold, $label_text);
                $y += 38;
                $prev_label = $label_text;
            }

            $rowTop = $y - 4;
            $rowBottom = $y + count($lines) * $lineHeight + 4;

            if ($item['type'] === 'todo') {
                $prioStr = ($item['priority'] >= 4) ? '!!!' : (($item['priority'] === 3) ? '!!' : '!');
                imagettftext($image, 19, 0, 24, $y + 21, $pure_black, $font_path_bold, $prioStr);

                foreach ($lines as $idx => $lineText) {
                    imagettftext($image, $fontSize, 0, 58, $y + 21 + ($idx * $lineHeight), $black, $font_path, $lineText);
                }

                $dueTag = $item['overdue'] ? $dt->format('d.m') : $dt->format('H:i');
                imagettftext($image, 16, 0, 576, $y + 21, $dark_gray, $font_path, $dueTag);
            } else {
                imagettftext($image, 19, 0, 22, $y + 21, $dark_gray, $font_path_bold, $dt->format('H:i'));

                foreach ($lines as $idx => $lineText) {
                    imagettftext($image, $fontSize, 0, 100, $y + 21 + ($idx * $lineHeight), $black, $font_path, $lineText);
                }
            }

            if ($item['blink']) {
                $bx = 16;
                $by = max(8, $rowTop);
                $bw = 624;
                $bh = min($height - $by, $rowBottom - $by);

                $bx = (int)(floor($bx / 8) * 8);
                $bw = (int)(ceil($bw / 8) * 8);
                if ($bx + $bw > $col_split_x - 4) {
                    $bw = (int)(floor((($col_split_x - 4) - $bx) / 8) * 8);
                }
                $by = (int)(floor($by / 2) * 2);
                $bh = (int)(ceil($bh / 2) * 2);

                if ($bw > 0 && $bh > 0) {
                    $blink_boxes[] = [
                        'x' => $bx,
                        'y' => $by,
                        'w' => $bw,
                        'h' => $bh,
                    ];
                }
            }

            $y += $rowHeight + 4;
        }
    }

    $side_x = 664;

    $day_num = date('j');
    $day_en = date('l');
    $month_num = (int)date('n');
    $year = date('Y');

    imagettftext($image, 46, 0, $side_x, 76, $ui_dark, $font_path_bold, $day_num);
    $day_offset_x = (strlen($day_num) === 1) ? 718 : 746;
    imagettftext($image, 20, 0, $day_offset_x, 50, $ui_dark, $font_path_bold, $pl_days[$day_en]);
    imagettftext($image, 16, 0, $day_offset_x, 78, $dark_gray, $font_path, $pl_months[$month_num] . " " . $year);
    imageline($image, $side_x, 94, $width - 16, 94, $ui_mid);

    $cal_x = 662;
    $cell_size = 41;
    $days_short_pl = ["Pn", "Wt", "Śr", "Cz", "Pt", "So", "Nd"];

    foreach ($days_short_pl as $i => $dName) {
        imagettftext($image, 14, 0, $cal_x + ($i * $cell_size) + 7, 124, $ui_dark, $font_path_bold, $dName);
    }

    $first_day_of_month = new DateTime('first day of this month', $tzWarsaw);
    $days_in_month      = (int)$first_day_of_month->format('t');
    $start_day_offset   = (int)$first_day_of_month->format('N') - 1;
    $today_day          = (int)$now->format('j');
    $cal_grid_y         = 136;

    for ($day = 1; $day <= $days_in_month; $day++) {
        $col = ($start_day_offset + $day - 1) % 7;
        $row = (int)floor(($start_day_offset + $day - 1) / 7);

        $x_pos = $cal_x + ($col * $cell_size);
        $y_pos = $cal_grid_y + ($row * $cell_size);
        $current_date_key = date('Y-m') . '-' . sprintf('%02d', $day);

        if (isset($calendar_days_map[$current_date_key])) {
            imagefilledrectangle($image, $x_pos + 2, $y_pos + 2, $x_pos + $cell_size - 2, $y_pos + $cell_size - 2, $event_day_gray);
            imagerectangle($image, $x_pos + 2, $y_pos + 2, $x_pos + $cell_size - 2, $y_pos + $cell_size - 2, $event_day_border);
        }

        if ($day === $today_day) {
            imagesetthickness($image, 3);
            imagerectangle($image, $x_pos + 2, $y_pos + 2, $x_pos + $cell_size - 2, $y_pos + $cell_size - 2, $pure_black);
            imagesetthickness($image, 1);
        }

        $offset_x = ($day < 10) ? 14 : 7;
        $dayFont = ($day === $today_day) ? $font_path_bold : $font_path;
        $dayColor = ($day === $today_day) ? $pure_black : $black;
        imagettftext($image, 18, 0, $x_pos + $offset_x, $y_pos + 28, $dayColor, $dayFont, (string)$day);
    }

    imageline($image, $side_x, 404, $width - 16, 404, $ui_mid);
    $totalTodos = $overdueCount + $upcomingTodoCount;
    imagettftext($image, 17, 0, $side_x, 432, $ui_dark, $font_path, "Zadania: " . $totalTodos);
    if ($overdueCount > 0) {
        imagettftext($image, 17, 0, $side_x, 458, $ui_dark, $font_path_bold, "Zaległe: " . $overdueCount);
    }

    if ($batV !== null && $batV > 2.5 && $batV < 5.0) {
        $currentBatSoc = (int)round(voltageToSoC($batV) * 100.0);
    } elseif (!empty($batteryLog)) {
        $currentBatSoc = (int)round((float)end($batteryLog)['soc']);
    } else {
        $currentBatSoc = null;
    }

    if ($currentBatSoc !== null && $currentBatSoc <= 20) {
        imagefilledrectangle($image, 664, 468, 944, 502, $pill_overdue);
        imagesetthickness($image, 2);
        imagerectangle($image, 664, 468, 944, 502, $pure_black);
        imagerectangle($image, 674, 478, 698, 492, $pure_black);
        imagesetthickness($image, 1);
        imagefilledrectangle($image, 699, 482, 702, 488, $pure_black);
        imagefilledrectangle($image, 677, 481, 681, 489, $pure_black);
        imagettftext($image, 14, 0, 710, 491, $pure_black, $font_path_bold, "NISKA BATERIA: " . $currentBatSoc . "%");
    }

    imagettftext($image, 14, 0, $side_x, 526, $dark_gray, $font_path, "Aktualizacja: " . $now->format('H:i'));
}

// 3. OUTPUT
ob_start();
imagejpeg($image, null, 90);
$jpg_data = ob_get_clean();
imagedestroy($image);

header('Content-Type: application/octet-stream');
header('Cache-Control: no-cache');
header('Connection: close');
$json = json_encode(['boxes' => $blink_boxes]);
$jsonLen = strlen($json);
$totalLength = 4 + $jsonLen + strlen($jpg_data);
header('Content-Length: ' . $totalLength);

echo pack('N', $jsonLen);
echo $json;
echo $jpg_data;
exit;
?>
