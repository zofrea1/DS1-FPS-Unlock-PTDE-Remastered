# Translations

The mod's in-game text (FPS Unlock Settings and its messages) in the languages the two games ship: French, German,
Italian, Spanish (Spain and Latin America), Brazilian Portuguese, Polish, Russian, Japanese, Korean, Traditional and
Simplified Chinese. The INI file, the log and the documentation stay in English.

The mod shows its text in the game's language. `Language` in the INI names another (`fr`, `de`, `it`, `es`,
`es-419`, `pt-BR`, `pl`, `ru`, `ja`, `ko`, `zh-TW`, `zh-CN`, `en`).

## Correcting a translation, or adding a language, without a new build

Put a file `Translations\<code>.txt` in the game folder (next to the game's EXE), for example
`Translations\de.txt`. Its lines replace the built-in translation of the same English text and add to it, so the file
only needs the lines you change. UTF-8, pairs of lines:

    > Frame rate cap
    = Bildratenbegrenzung

- The `>` line is the English text exactly as the mod has it: copy it from `strings.txt` here (or from
  `lang/strings.txt` of Prepare to Co-op for that mod's text).
- `\n` is a line break, `\\` a backslash, `\s` a space at the very start or end of a text (pieces of a sentence that
  the mod joins around a name or a number have them).
- `%d`, `%s`, `%ls` and the like stand for a number or a word: keep the same ones in the same order. `%.0s` in place
  of a `%s` takes the word and prints nothing (for an English plural's "s").
- `{}` stands for a name or number. Keep as many; to change their order write `{1}`, `{2}` for the first, the second.
- A language the mod does not have works the same way with `Language = en` and a file `Translations\en.txt`.

Corrections are welcome as pull requests to the files here.

## For a build

- `strings.txt`: every English text, made by `python tools/lang.py extract lang <sources>` (the page's tables, `tr()`
  and `TR()` in the code). Not edited by hand.
- `<code>.txt`: one translation each.
- `python tools/lang.py check lang` lists what is missing, no longer used, or has other `%` conversions than the
  English.
- `python tools/lang.py build lang src/common/lang_data.cpp kFpsUnlockLang` packs them into the DLL's source. A line
  with no translation, or with a mistake in its conversions, is left out and shows in English.
