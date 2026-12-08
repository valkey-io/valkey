# Valkey documentation

The command pages and topics published on [valkey.io](https://valkey.io/docs/).
Each module keeps its own pages in the same layout in its repository.
The man pages are built from these files by
[valkey-doc](https://github.com/valkey-io/valkey-doc).

## Links

Links between pages are *relative* and point directly to the `.md` files.
Don't start links with `/`.
In text editors and in the GitHub user interface, it's possible to click on the
links to open the corresponding Markdown page.

Examples: `../commands/get.md` or `replication.md`.

A few exceptions are links to the `topics/`, `commands/`, `clients/` and
`modules/` directories, which end with a slash. These pages are generated (with
the exception of `topics/` which is in `topics/index.md`).

Examples: `../commands/#sorted-set`, `../topics/`, `./`.

Links to a page in another repository, such as a module's topic, are absolute:
`https://valkey.io/topics/<name>/` or `https://valkey.io/commands/<name>/`.

## Topics

The files under `topics/` are generic documentation pages. The `index.md` page is a starting point.
When adding a topic, also add it to the menu (see [Menu](#menu)).

In the top of these files, there's a frontmatter metadata section, between two
lines of three dashes (`---`). These are YAML fields of which we use only the
`title` field (and possibly `linkTitle`). The title field is used instead of an
H1 heading in each of the pages.

The Module API reference (`https://valkey.io/topics/modules-api-ref/`) is
generated from the doc comments in [`src/module.c`](../src/module.c) by
[`utils/generate-module-api-doc.rb`](../utils/generate-module-api-doc.rb).
To change it, edit the doc comments.

## Commands

The command pages under `commands/` are not complete without the metadata in
the JSON files in [`src/commands/`](../src/commands/).
The content of these JSON files is combined with the Markdown files when the
documentation is rendered.

For each command there's a Markdown file with a complete, human-readable
description.
We process these files to provide a better experience.

*   Inside text, all commands should be written in all caps, in between
    backticks.
    For example: `INCR`.

Each command page has a `## Reply` section.
It's placed before the `## Notes` and `## Examples` sections, or at the end of
the page if there are none.
It describes the reply in both RESP2 and RESP3.
It uses the RESP3 types, written as plain words: "array", "string",
"integer", "double", "map", "set", "verbatim string" and "null".
The [protocol specification](topics/protocol.md) explains how each type is
represented in RESP2.
A value in backticks, such as `OK`, is a simple string.
Other simple strings are written as "Simple string".
Here's an example:

```markdown
## Reply

One of the following:

* String: the value of the key.
* Null: if the key does not exist.
```

## Menu

The documentation menu on the website is defined in [`nav.yml`](nav.yml).
It groups the topics into sections and relates commands to the topic that
explains them.
The website uses this for the menu in the left column, for breadcrumbs, and to
list a topic's commands in the menu.

When adding a topic, add it to a section in `nav.yml`.
When adding a command, check that a menu entry covers it.
Commands can be covered by their command group (e.g. `list`), their container
command (e.g. `ACL` for all `ACL` subcommands) or their name (e.g. `BGSAVE`).
The format is described in the comments at the top of `nav.yml`.

Topics and commands provided by modules are listed in the module's own
`docs/nav.yml`, which the website merges into the menu.
A module file can add topics to a section in `nav.yml` or add a section of its
own.

Pages that aren't in the menu are still published and listed in the alphabetical
index on the website's topics page and in the command reference, but they're
harder to find, so please keep the menu up to date.

## Styling guidelines

Please use the following formatting rules (aiming for smaller diffs that are easier to review):

* Please avoid writing lines that are too long.
  That makes the diff harder to review when only one word is changed.
* Single linebreaks are not significant in Markdown, so when editing an existing
  sentence or paragraph, don't change the existing linebreaks. That just makes
  reviewing harder.
* Start every sentence on a new line.

## Checking your work

CI checks the spelling with the
[spellchecker-cli package](https://www.npmjs.com/package/spellchecker-cli).
To run it locally, from the root of the repository:

```bash
npm install --global spellchecker-cli
spellchecker --config .config/spellchecker.yml
```

Any exceptions you need for spelling can be added to
[`.config/spellchecker-wordlist.txt`](../.config/spellchecker-wordlist.txt).
Text within backticks is not checked, so using backticks for command names,
parameter values and similar is a good idea to avoid getting spelling errors for
things like that.
