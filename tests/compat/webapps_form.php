<?php
// P3.13: i valori predefiniti di un modulo HTML, come li manderebbe un browser, codificati per un POST.
//   php webapps_form.php PAGINA.html ID_O_NAME_DEL_MODULO [nome=valore ...]
// Le coppie date sulla riga di comando sostituiscono i valori del modulo con lo stesso nome.
libxml_use_internal_errors(true);
$doc = new DOMDocument();
$doc->loadHTML(file_get_contents($argv[1]));
$xp = new DOMXPath($doc);
$form = $doc->getElementById($argv[2]) ?? $xp->query('//form[@name="' . $argv[2] . '"]')->item(0);
if (!$form) { fwrite(STDERR, "form $argv[2] not found\n"); exit(1); }
$pairs = [];
foreach ($xp->query('.//input|.//select|.//textarea', $form) as $el) {
    $name = $el->getAttribute('name');
    if ($name === '' || $el->hasAttribute('disabled')) continue;
    $tag = strtolower($el->nodeName);
    if ($tag === 'input') {
        $type = strtolower($el->getAttribute('type') ?: 'text');
        if (in_array($type, ['submit', 'button', 'image', 'reset', 'file'])) continue;
        if (($type === 'checkbox' || $type === 'radio') && !$el->hasAttribute('checked')) continue;
        $val = $el->hasAttribute('value') ? $el->getAttribute('value') : ($type === 'checkbox' ? 'on' : '');
        $pairs[] = [$name, $val];
    } elseif ($tag === 'textarea') {
        $pairs[] = [$name, $el->textContent];
    } else {
        $opts = $xp->query('.//option', $el);
        $chosen = [];
        foreach ($opts as $o) if ($o->hasAttribute('selected')) $chosen[] = $o;
        if (!$chosen && $opts->length && !$el->hasAttribute('multiple')) $chosen[] = $opts->item(0);
        foreach ($chosen as $o) $pairs[] = [$name, $o->hasAttribute('value') ? $o->getAttribute('value') : $o->textContent];
    }
}
foreach (array_slice($argv, 3) as $kv) {
    [$k, $v] = explode('=', $kv, 2);
    $pairs = array_values(array_filter($pairs, fn($p) => $p[0] !== $k));
    $pairs[] = [$k, $v];
}
echo implode('&', array_map(fn($p) => rawurlencode($p[0]) . '=' . rawurlencode($p[1]), $pairs));
