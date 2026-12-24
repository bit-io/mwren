# mwren

Osadzanie języka Wren w programach H# budowanych przez bit. Biblioteka inspirowana mlua.

## Wymagania

- H# 1.1 lub nowszy (edycja 2027). Wydana binarka 1.0 nie wystarczy.
- bit, cc, ar, make, g++.

VM Wren 0.4.0 jest dołączona w `native/wren`.

## Użycie

```
[dependencies]
-> mwren
--> path => ../mwren
```

```
using: 2027

get [bit::mwren as mw] from [*]

fn main() is
    let vm: mw::Wren = mw::new_vm()
    let (n, problem) = vm.eval_int("6 * 7")
    if problem != "" is ewrite(problem) end
    writeln(to_string(n))
    let closed: err = vm.close()
end
```

Przykład: `examples/game` (`bit build --release`). Testy: `tests` (`bit build`, potem uruchom binarkę z tego katalogu).

## Limity dla skryptów

```
vm.set_limits(1000000, 500, 16777216)   ;; kroki, milisekundy, bajty; 0 = bez limitu
let problem: err = vm.exec("while (true) {{}}")
let info: mw::ScriptError = vm.last_error()   ;; info.kind == "steps"
```

Kroki i czas liczone są od nowa dla każdego `exec` i wywołania. `Fiber.try` nie przechwytuje przekroczenia limitu.
Limity są sprawdzane przy wywołaniach metod i obiegach pętli, więc:

- limit pamięci jest miękki: jedna ogromna alokacja (np. `List.filled`) może go przekroczyć;
- czas kompilacji i czas spędzony wewnątrz jednej funkcji hosta nie są przerywane.

`last_error()` opisuje ostatnie nieudane uruchomienie skryptu. Pola: `kind` (`compile`, `runtime`, `steps`,
`time`, `memory`), `modname`, `line`, `message`, `trace`.

## Funkcje hosta i obiekty

- `call.int_arg(0)`, `num_arg`, `str_arg`, `bool_arg` zwracają `(wartość, err)` z numerem argumentu.
- `call.arg_ref(0)` i `call.this_ref()` dają `Ref`, który można zachować (np. callback) i zwolnić przez `free`.
- `call.same_arg(0)` i `call.same_this()` jako wynik oddają skryptowi ten sam obiekt.
- Nie zwalniaj `Ref` przed powrotem funkcji, jeśli zwracasz `ref.value()`.

## Ważne: domknięcia

H# 1.1 chwyta przez referencję zmienne, które domknięcie modyfikuje. Domknięcie przekazane do mwren powinno
tylko wołać zwykłą funkcję i mieć jawne typy parametrów, inaczej grozi segfault.

## Ograniczenia

- Funkcja hosta nie może wywołać tej samej VM.
- Limit 512 metod i 64 klas hosta, 16 argumentów.
- Liczby całkowite są dokładne do ±2^53, napisy kończą się na bajcie zerowym.
- Limity nie są włączone domyślnie i nie zastępują izolacji procesu.
- Testowane na Linux x86_64.

## Poprawki w Wrenie

W `native/wren/vm/wren_compiler.c` naprawione są dwa błędy GC z Wren 0.4.0 (komentarze `mwren patch`).

Poza tym `wren_vm.c` zawiera hak limitów.

## Testy mostka

`make -C native check` (AddressSanitizer i GC przy każdej alokacji). Publikacja: `docs/PUBLISHING.md`.

## Licencja

MIT. Wren ma własną licencję (`native/wren/LICENSE`).
