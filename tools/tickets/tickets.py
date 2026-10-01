"""Ticket store CLI: the one way the PM and the agents create and edit tickets.

Tickets are JSON files in .claude/tickets/ (one per ticket, named after its id: the configured
id_prefix plus four digits, e.g. XY-0001.json), validated against .claude/tickets/ticket.schema.json;
tag colours live in .claude/tickets/tags.json. The viewer (serve.py) only reads them. Rules and field
meanings: .claude/docs/tickets.md.

    python <CLI_DIR>/tickets.py new --summary "..." --severity medium --owner <area> --author pm \
        --tags bug --body-file <path to a markdown file, or - for stdin>
    python <CLI_DIR>/tickets.py set XY-0004 --status in_progress --add-tag docs
    python <CLI_DIR>/tickets.py list --active --owner <area>
    python <CLI_DIR>/tickets.py show XY-0004
    python <CLI_DIR>/tickets.py validate
    python <CLI_DIR>/tickets.py import <file.json> [--dry-run]
    python <CLI_DIR>/tickets.py import --abort-interrupted

import creates one ticket per record of a JSON array, in input order, with the ids `new` would give and
the records' own created / updated times: for moving in from another tracker. It validates the store and
every record first and writes nothing unless all pass (the record format: import_ticket). A failure or
Ctrl+C part-way removes what the run wrote. A killed import leaves a journal and files behind: the next
import refuses to start, and --abort-interrupted removes exactly what the journal lists (write_import,
abort_interrupted).

<CLI_DIR> is this file's folder (src/tools/tickets or tools/tickets). The repository root is the
nearest folder at or above it that holds .claude/tickets/config.json, whose keys set the project's
values (id_prefix and store_name are required; see load_config).

Stdlib only. Console output is ASCII (show re-encodes a body with errors replaced); files are read
and written as UTF-8 with LF line endings.
"""

import argparse
import hashlib
import json
import os
import re
import sys
import time
from datetime import datetime, timezone

script_dir = os.path.dirname(os.path.abspath(__file__))
config_relative_path = os.path.join(".claude", "tickets", "config.json")
# Every pattern below is checked with fullmatch, never match: Python's "$" also matches before a final newline,
# so a value such as "XY-" plus a newline would pass a $-anchored match.
# id_prefix: a capital letter, then capitals or digits, then a hyphen (e.g. XY- or AB2-).
id_prefix_pattern = re.compile(r"^[A-Z][A-Z0-9]*-$")
# A colour written #rrggbb, either case: tag colours and icon_color.
colour_pattern = re.compile(r"^#[0-9a-fA-F]{6}$")
default_first_ticket_number = 1
# The background make_icons.py paints: Visual Studio blue, the colour 1.1.0 always baked.
default_icon_color = "#007acc"


class ticket_error(Exception):
	pass


def find_repo_root(start):
	"""The nearest folder at or above start that holds .claude/tickets/config.json, or None."""
	folder = start
	while True:
		if os.path.isfile(os.path.join(folder, config_relative_path)):
			return folder
		parent = os.path.dirname(folder)
		if parent == folder:
			return None
		folder = parent


def default_viewer_service(store_name):
	"""Lowercase store_name, runs of anything but a-z and 0-9 -> '-', trimmed, plus '-tickets'."""
	slug = re.sub(r"[^a-z0-9]+", "-", store_name.lower()).strip("-")
	return slug + "-tickets" if slug else "tickets"


def load_config(path):
	"""The project's settings from config.json, with every optional key filled in.

	Required: id_prefix, store_name. Optional: first_ticket_number (1), short_name (store_name),
	viewer_service (from store_name), theme_key (viewer_service + '-theme'), server_version
	(viewer_service), icon_text (id_prefix without the hyphen, at most 3 characters), icon_color (the
	icons' background as #rrggbb, either case, kept as written; #007acc). viewer_port is read by
	serve.py only. Unknown keys are kept and ignored.
	"""
	name = ".claude/tickets/config.json"
	try:
		with open(path, "r", encoding="utf-8-sig") as handle:
			config = json.load(handle)
	except OSError as error:
		raise ticket_error("{}: unreadable ({})".format(name, error))
	except ValueError as error:
		raise ticket_error("{}: not valid JSON ({})".format(name, error))
	if not isinstance(config, dict):
		raise ticket_error(name + ": expected a JSON object of settings")
	for key in ("id_prefix", "store_name"):
		if key not in config:
			raise ticket_error("{}: missing required key '{}'".format(name, key))
	if not isinstance(config["id_prefix"], str) or not id_prefix_pattern.fullmatch(config["id_prefix"]):
		raise ticket_error("{}: id_prefix must be a capital letter, then capitals or digits, then '-' "
			"(e.g. XY-), not {}".format(name, json.dumps(config["id_prefix"])))
	if not isinstance(config["store_name"], str) or not config["store_name"].strip():
		raise ticket_error(name + ": store_name must be a non-empty string")
	config.setdefault("first_ticket_number", default_first_ticket_number)
	number = config["first_ticket_number"]
	if not isinstance(number, int) or isinstance(number, bool) or number < 0:
		raise ticket_error(name + ": first_ticket_number must be a whole number, 0 or more")
	config.setdefault("short_name", config["store_name"])
	config.setdefault("viewer_service", default_viewer_service(config["store_name"]))
	if isinstance(config["viewer_service"], str):
		config.setdefault("theme_key", config["viewer_service"] + "-theme")
		config.setdefault("server_version", config["viewer_service"])
	config.setdefault("icon_text", config["id_prefix"].rstrip("-")[:3])
	config.setdefault("icon_color", default_icon_color)
	if not isinstance(config["icon_color"], str) or not colour_pattern.fullmatch(config["icon_color"]):
		raise ticket_error("{}: icon_color must be a colour written #rrggbb (e.g. {}), not {}".format(
			name, default_icon_color, json.dumps(config["icon_color"])))
	return config


def configure():
	"""Find the repository and read its config; a clean ERROR and exit 1 when either is missing."""
	root = find_repo_root(script_dir)
	if root is None:
		print("ERROR no .claude/tickets/config.json in {} or any folder above it; the tool must sit "
			"inside the repository whose store it serves".format(script_dir).encode("ascii", "replace").decode("ascii"))
		sys.exit(1)
	try:
		return root, load_config(os.path.join(root, config_relative_path))
	except ticket_error as error:
		print("ERROR " + str(error).encode("ascii", "replace").decode("ascii"))
		sys.exit(1)


repo_root, config = configure()
tickets_dir = os.path.join(repo_root, ".claude", "tickets")
schema_path = os.path.join(tickets_dir, "ticket.schema.json")
tags_path = os.path.join(tickets_dir, "tags.json")
config_path = os.path.join(tickets_dir, "config.json")

id_prefix = config["id_prefix"]
# Four digits keep the file names sorting; the schema accepts more once past 9999.
id_digits = 4
first_ticket_number = config["first_ticket_number"]
id_pattern = re.compile("^" + re.escape(id_prefix) + r"[0-9]{4,}$")
ticket_file_pattern = re.compile("^" + re.escape(id_prefix) + r"([0-9]{4,})\.json$")
# Canonical field order on disk, so every file diffs the same way.
field_order = ["id", "summary", "status", "severity", "owner_area", "target_patch", "tags",
	"author", "created", "updated", "links", "body"]
link_kinds = ["commits", "files", "tickets"]
active_statuses = ["open", "in_progress", "in_review", "blocked"]
default_target_patch = "next"
# Column widths for `list`; the summary takes what is left of a 120-column console.
list_summary_width = 64
# What utc_now() writes, and the only form `import` takes for created and updated.
timestamp_format = "%Y-%m-%dT%H:%M:%SZ"
timestamp_pattern = re.compile(r"^[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}:[0-9]{2}Z$")
# `import`: a record's keys. owner and target are the names `new` uses; the ticket file's own names work too.
import_required = ["summary", "severity", "owner_area", "author"]
import_aliases = {"owner_area": ["owner", "owner_area"], "target_patch": ["target", "target_patch"]}
import_keys = ["summary", "severity", "owner", "owner_area", "author", "status", "target", "target_patch",
	"tags", "body", "links", "created", "updated", "id"]
# At most this many FAIL lines are printed, each cut to this many characters.
import_shown_failures = 100
import_failure_width = 300
# A file another process holds for a moment (the viewer reading it, a scanner) is tried again this often.
busy_file_attempts = 5
busy_file_wait_seconds = 0.2
# `new` takes the next id again this often when another writer took the one it chose.
new_id_attempts = 20
# The fields that are one line each: `list` and the viewer print them in a row.
one_line_fields = ["summary", "target_patch"]
# What ends a line there: everything str.splitlines() splits on (LF, CR, VT, FF, FS, GS, RS, NEL, U+2028, U+2029).
line_break_characters = "\n\r\x0b\x0c\x1c\x1d\x1e\x85\u2028\u2029"
# What an import leaves in the tickets folder while it runs, and when it is killed: its journal and its
# temporary tickets. No name here is a ticket file's.
import_leftover_pattern = re.compile(r"^.*\.import-.*\.tmp$")
import_journal_pattern = re.compile(r"^journal\.import-([0-9]+)\.tmp$")
sha256_pattern = re.compile(r"^[0-9a-f]{64}$")
# At most this many names are listed in one message.
shown_names = 5


def utc_now():
	return datetime.now(timezone.utc).replace(microsecond=0).strftime(timestamp_format)


def read_json(path):
	with open(path, "r", encoding="utf-8") as handle:
		return json.load(handle)


def ordered(ticket):
	result = {name: ticket[name] for name in field_order if name in ticket}
	for name in ticket:
		if name not in result:
			result[name] = ticket[name]
	return result


def ticket_text(ticket):
	return json.dumps(ordered(ticket), indent=2, ensure_ascii=False) + "\n"


def write_failed(ticket, error, outcome):
	return ticket_error("could not write {}.json ({}); {}".format(ticket["id"], one_line(error), outcome))


def write_temp(ticket, kind, outcome):
	"""The ticket written to a temporary name beside its file (temp_path); the temporary file's path. outcome is
	what a failure leaves, for the message: the ticket is unchanged, or no ticket was created."""
	temp = temp_path(ticket["id"], kind)
	try:
		with open(temp, "w", encoding="utf-8", newline="\n") as handle:
			handle.write(ticket_text(ticket))
	except BaseException as error:
		remove_created([temp])
		if isinstance(error, OSError):
			raise write_failed(ticket, error, outcome)
		raise
	return temp


def write_ticket(ticket):
	"""Rewrite an existing ticket (`set`): written whole to a temporary name, then moved over the file, so a
	failure part-way leaves the ticket as it was and never a cut-off file."""
	path = ticket_path(ticket["id"])
	unchanged = "the ticket is unchanged"
	temp = write_temp(ticket, "set", unchanged)
	try:
		when_not_busy(os.replace, temp, path)
	except PermissionError:
		# Windows refuses the move while another process keeps the file open; it mostly allows writing into it.
		remove_created([temp])
		try:
			handle = open(path, "w", encoding="utf-8", newline="\n")
		except OSError as error:
			raise write_failed(ticket, error, unchanged)
		try:
			with handle:
				handle.write(ticket_text(ticket))
		except OSError as error:
			raise write_failed(ticket, error, "the file may be cut off: run validate, then set it again")
	except BaseException as error:
		remove_created([temp])
		if isinstance(error, OSError):
			raise write_failed(ticket, error, unchanged)
		raise
	return path


def create_ticket(ticket):
	"""Write a new ticket (`new`) under the next id and return that id. The file is created exclusively: when
	another writer took the id meanwhile, the next one is taken instead, and no file is ever replaced."""
	for attempt in range(new_id_attempts):
		ticket["id"] = next_id()
		if attempt == 0:
			# Once is enough: a later id changes no answer. A link to it was refused here as dangling.
			check_before_write(ticket)
		temp = write_temp(ticket, "new", "no ticket was created")
		try:
			place_new_file(temp, ticket_path(ticket["id"]), [])
			return ticket["id"]
		except FileExistsError:
			pass
		except OSError as error:
			raise write_failed(ticket, error, "no ticket was created")
		finally:
			remove_created([temp])
	raise ticket_error("no free id after {} tries: other writers kept taking the next one; run it again".format(
		new_id_attempts))


def ticket_path(ticket_id):
	return os.path.join(tickets_dir, ticket_id + ".json")


def normalize_id(text):
	value = text.strip().upper()
	if value.isdigit():
		value = id_prefix + value.zfill(id_digits)
	if not id_pattern.fullmatch(value):
		raise ticket_error("not a ticket id: " + text)
	return value


def ticket_files():
	if not os.path.isdir(tickets_dir):
		return []
	names = [name for name in os.listdir(tickets_dir) if ticket_file_pattern.fullmatch(name)]
	return sorted(names, key=lambda name: int(ticket_file_pattern.fullmatch(name).group(1)))


def load_tags():
	return read_json(tags_path)


def load_all():
	"""Every ticket that parses, plus one problem string per file that does not."""
	tickets = []
	problems = []
	for name in ticket_files():
		path = os.path.join(tickets_dir, name)
		try:
			tickets.append(read_json(path))
		except (OSError, ValueError) as error:
			problems.append("{}: unreadable JSON ({})".format(name, error))
	return tickets, problems


def load_ticket(ticket_id):
	path = ticket_path(ticket_id)
	if not os.path.isfile(path):
		raise ticket_error("no such ticket: " + ticket_id)
	return read_json(path)


def next_id():
	numbers = [int(ticket_file_pattern.fullmatch(name).group(1)) for name in ticket_files()]
	# The ids an import has claimed in its journal are taken too, placed or not: `new` goes after its batch.
	for name in import_leftovers():
		journal = read_journal(name) if import_journal_pattern.fullmatch(name) else None
		if journal:
			numbers += [int(ticket_id[len(id_prefix):]) for ticket_id in journal["files"]]
	number = max(numbers + [first_ticket_number - 1]) + 1
	return id_prefix + str(number).zfill(id_digits)


# --- validation: the subset of JSON Schema that ticket.schema.json uses -------------------------

def resolve_ref(schema_root, node):
	while "$ref" in node:
		reference = node["$ref"]
		if not reference.startswith("#/"):
			raise ticket_error("unsupported $ref: " + reference)
		target = schema_root
		for part in reference[2:].split("/"):
			target = target[part]
		node = target
	return node


def type_matches(value, expected):
	checks = {
		"object": lambda v: isinstance(v, dict),
		"array": lambda v: isinstance(v, list),
		"string": lambda v: isinstance(v, str),
		"integer": lambda v: isinstance(v, int) and not isinstance(v, bool),
		"boolean": lambda v: isinstance(v, bool),
	}
	if expected not in checks:
		raise ticket_error("unsupported schema type: " + expected)
	return checks[expected](value)


def pattern_found(pattern, value):
	"""JSON Schema's pattern test: a search, where a closing "$" ends the value, never before a final newline."""
	if pattern.endswith("$"):
		body = pattern[:-1]
		# An odd run of backslashes before the "$" escapes it: a literal dollar sign, not an anchor.
		if (len(body) - len(body.rstrip("\\"))) % 2 == 0:
			pattern = body + r"\Z"
	return re.search(pattern, value) is not None


def schema_errors(schema_root, node, value, where):
	node = resolve_ref(schema_root, node)
	errors = []
	expected = node.get("type")
	if expected and not type_matches(value, expected):
		return ["{}: expected {}".format(where, expected)]
	if "enum" in node and value not in node["enum"]:
		errors.append("{}: '{}' is not one of {}".format(where, one_line(value), ", ".join(node["enum"])))
	if isinstance(value, str):
		if "minLength" in node and len(value) < node["minLength"]:
			errors.append("{}: shorter than {}".format(where, node["minLength"]))
		if "maxLength" in node and len(value) > node["maxLength"]:
			errors.append("{}: longer than {}".format(where, node["maxLength"]))
		if "pattern" in node and not pattern_found(node["pattern"], value):
			errors.append("{}: '{}' does not match {}".format(where, one_line(value), node["pattern"]))
	if isinstance(value, list):
		if node.get("uniqueItems") and len(set(json.dumps(item) for item in value)) != len(value):
			errors.append("{}: duplicate entries".format(where))
		if "items" in node:
			for index, item in enumerate(value):
				errors += schema_errors(schema_root, node["items"], item, "{}[{}]".format(where, index))
	if isinstance(value, dict):
		for name in node.get("required", []):
			if name not in value:
				errors.append("{}: missing '{}'".format(where, name))
		properties = node.get("properties", {})
		for name, item in value.items():
			if name in properties:
				errors += schema_errors(schema_root, properties[name], item, where + "." + name)
			elif node.get("additionalProperties") is False:
				errors.append("{}: unknown field '{}'".format(where, one_line(name)))
	return errors


def tag_errors(tags):
	errors = []
	if not isinstance(tags, dict):
		return ["tags.json: expected an object of tag name -> {color, description}"]
	for name, entry in tags.items():
		if not re.fullmatch(r"^[a-z0-9_]+$", name):
			errors.append("tags.json: bad tag name '{}'".format(one_line(name)))
		if not isinstance(entry, dict) or not colour_pattern.fullmatch(str(entry.get("color", ""))):
			errors.append("tags.json: '{}' needs a #rrggbb color".format(one_line(name)))
	return errors


def store_errors(ticket, tags, known_ids, file_name=None):
	"""The checks a schema cannot express, for a ticket that passed it: (field, what is wrong) pairs."""
	errors = []
	# The schema accepts any prefix (it is shared by every project); the store takes only its own.
	if not id_pattern.fullmatch(ticket["id"]):
		errors.append(("id", "id {} does not start with this store's prefix {} (config.json id_prefix)".format(
			ticket["id"], id_prefix)))
	if file_name and file_name != ticket["id"] + ".json":
		errors.append(("id", "file name does not match id {}".format(ticket["id"])))
	for tag in ticket["tags"]:
		if tag not in tags:
			errors.append(("tags", "unknown tag '{}' (define it in tags.json)".format(one_line(tag))))
	for linked in ticket["links"]["tickets"]:
		if not id_pattern.fullmatch(linked):
			errors.append(("links.tickets", "ticket link {} does not start with this store's prefix {} (config.json id_prefix)".format(
				linked, id_prefix)))
		elif linked == ticket["id"]:
			errors.append(("links.tickets", "links to itself"))
		elif linked not in known_ids:
			errors.append(("links.tickets", "dangling ticket link {}".format(linked)))
	if ticket["updated"] < ticket["created"]:
		errors.append(("updated", "updated is earlier than created"))
	return errors


def has_line_break(text):
	return any(character in text for character in line_break_characters)


def line_break_errors(ticket):
	"""The one-line fields that hold a line break, as (field, what is wrong) pairs. The schema has no rule for it."""
	return [(field, "has a line break; it must be one line") for field in one_line_fields
		if isinstance(ticket.get(field), str) and has_line_break(ticket[field])]


def refuse_line_breaks(args):
	"""`new` and `set`: --summary and --target are one line each."""
	for option, value in (("--summary", args.summary), ("--target", args.target)):
		if value is not None and has_line_break(value):
			raise ticket_error(option + " has a line break; it must be one line")


def ticket_errors(ticket, schema, tags, known_ids, file_name=None):
	where = file_name or ticket.get("id", "?")
	errors = schema_errors(schema, schema, ticket, where)
	errors += ["{}.{}: {}".format(where, field, problem) for field, problem in line_break_errors(ticket)]
	if errors:
		return errors
	return ["{}: {}".format(where, problem) for _, problem in store_errors(ticket, tags, known_ids, file_name)]


def validate_all():
	schema = read_json(schema_path)
	tags = load_tags()
	errors = tag_errors(tags)
	tickets, problems = load_all()
	errors += problems
	known_ids = set()
	for ticket in tickets:
		ticket_id = ticket.get("id") if isinstance(ticket, dict) else None
		if ticket_id in known_ids:
			errors.append("duplicate id " + str(ticket_id))
		known_ids.add(ticket_id)
	for name in ticket_files():
		path = os.path.join(tickets_dir, name)
		try:
			ticket = read_json(path)
		except (OSError, ValueError):
			continue
		if not isinstance(ticket, dict):
			errors.append(name + ": not a JSON object")
			continue
		errors += ticket_errors(ticket, schema, tags, known_ids, name)
	return len(tickets), errors


def check_before_write(ticket):
	schema = read_json(schema_path)
	tags = load_tags()
	tickets, _ = load_all()
	known_ids = {item.get("id") for item in tickets if isinstance(item, dict)} | {ticket["id"]}
	errors = ticket_errors(ticket, schema, tags, known_ids)
	if errors:
		raise ticket_error("refusing to write an invalid ticket:\n  " + "\n  ".join(errors))


# --- commands -----------------------------------------------------------------------------------

def split_list(text):
	if not text:
		return []
	return [part.strip() for part in text.split(",") if part.strip()]


def read_body(path):
	if path == "-":
		data = sys.stdin.buffer.read()
		return data.decode("utf-8-sig").replace("\r\n", "\n")
	with open(path, "r", encoding="utf-8-sig") as handle:
		return handle.read().replace("\r\n", "\n")


def add_unique(items, additions):
	for item in additions:
		if item not in items:
			items.append(item)


def apply_link_arguments(ticket, args):
	add_unique(ticket["links"]["tickets"], [normalize_id(item) for item in args.link_ticket or []])
	add_unique(ticket["links"]["files"], args.link_file or [])
	add_unique(ticket["links"]["commits"], args.link_commit or [])


def command_new(args):
	refuse_line_breaks(args)
	now = utc_now()
	ticket = {
		"id": next_id(),
		"summary": args.summary,
		"status": args.status,
		"severity": args.severity,
		"owner_area": args.owner,
		"target_patch": args.target,
		"tags": split_list(args.tags),
		"author": args.author,
		"created": now,
		"updated": now,
		"links": {kind: [] for kind in link_kinds},
		"body": read_body(args.body_file) if args.body_file else "",
	}
	apply_link_arguments(ticket, args)
	create_ticket(ticket)
	print("created {} - {}".format(ticket["id"], ascii_text(ticket["summary"])))


def command_set(args):
	refuse_line_breaks(args)
	ticket = load_ticket(normalize_id(args.id))
	for field, value in [("summary", args.summary), ("status", args.status), ("severity", args.severity),
			("owner_area", args.owner), ("target_patch", args.target), ("author", args.author)]:
		if value is not None:
			ticket[field] = value
	if args.tags is not None:
		ticket["tags"] = split_list(args.tags)
	add_unique(ticket["tags"], split_list(args.add_tag))
	ticket["tags"] = [tag for tag in ticket["tags"] if tag not in split_list(args.remove_tag)]
	if args.body_file:
		ticket["body"] = read_body(args.body_file)
	if args.append_body_file:
		# Appended as its own paragraph block; the existing body is never rewritten.
		ticket["body"] = ticket["body"].rstrip("\n") + "\n\n" + read_body(args.append_body_file).strip("\n") + "\n"
	apply_link_arguments(ticket, args)
	ticket["updated"] = utc_now()
	check_before_write(ticket)
	write_ticket(ticket)
	print("updated {} ({} {} {})".format(ticket["id"], ticket["status"], ticket["severity"], ticket["owner_area"]))


def ascii_text(text):
	return text.encode("ascii", "replace").decode("ascii")


def one_line(value):
	"""A value echoed in a problem message, with line breaks written out so the message stays one line."""
	return str(value).replace("\r", "\\r").replace("\n", "\\n")


def matches(ticket, args):
	statuses = split_list(args.status) or (active_statuses if args.active else [])
	checks = [
		not statuses or ticket.get("status") in statuses,
		not args.severity or ticket.get("severity") in split_list(args.severity),
		not args.owner or ticket.get("owner_area") in split_list(args.owner),
		not args.target or ticket.get("target_patch") == args.target,
		not args.tag or all(tag in ticket.get("tags", []) for tag in split_list(args.tag)),
	]
	if args.text:
		needle = args.text.lower()
		checks.append(needle in (ticket.get("summary", "") + "\n" + ticket.get("body", "")).lower())
	return all(checks)


def command_list(args):
	tickets, problems = load_all()
	shown = [ticket for ticket in tickets if isinstance(ticket, dict) and matches(ticket, args)]
	# The id column fits the longest shown id (8 at least, so ids of 8 characters or fewer print as always).
	id_width = max([8] + [len(str(ticket.get("id", "?"))) for ticket in shown])
	for ticket in shown:
		summary = ascii_text(ticket.get("summary", ""))
		if len(summary) > list_summary_width:
			summary = summary[:list_summary_width - 3] + "..."
		print("{:<{}} {:<11} {:<8} {:<7} {}".format(ticket.get("id", "?"), id_width, ticket.get("status", "?"),
			ticket.get("severity", "?"), ticket.get("owner_area", "?"), summary))
	print("{} of {} tickets".format(len(shown), len(tickets)))
	for problem in problems:
		print("WARNING " + problem)


def command_show(args):
	ticket = load_ticket(normalize_id(args.id))
	for field in field_order:
		if field in ("body", "links"):
			continue
		value = ticket.get(field)
		if isinstance(value, list):
			value = ", ".join(value)
		print("{:<15} {}".format(field + ":", ascii_text(str(value))))
	for kind in link_kinds:
		items = ticket.get("links", {}).get(kind, [])
		if items:
			print("{:<15} {}".format("links." + kind + ":", ascii_text(", ".join(items))))
	print("")
	print(ascii_text(ticket.get("body", "")))


def command_validate(args):
	count, errors = validate_all()
	for error in errors:
		print("FAIL " + ascii_text(error))
	if errors:
		print("{} problem(s) in {} ticket(s)".format(len(errors), count))
		return 1
	print("OK: {} tickets valid against the schema, tags and links".format(count))
	return 0


# --- import: many tickets from one JSON file, all or none ----------------------------------------

def unique_keys(pairs):
	"""json's object hook: a key written twice is an error, where json would silently keep the last."""
	result = {}
	for key, value in pairs:
		if key in result:
			raise ValueError("the key {} is written twice in one object".format(shown(key)))
		result[key] = value
	return result


def shown(value):
	"""A value from the import file echoed in a message: JSON text (ASCII, one line), cut when long."""
	try:
		text = json.dumps(value)
	except (TypeError, ValueError):
		text = one_line(repr(value))
	return text if len(text) <= 80 else text[:77] + "..."


def shown_key(key):
	text = one_line(key)
	return text if len(text) <= 60 else text[:57] + "..."


def read_import_file(path):
	"""The file's records: UTF-8 (a BOM is accepted) holding one JSON array."""
	try:
		with open(path, "r", encoding="utf-8-sig") as handle:
			records = json.load(handle, object_pairs_hook=unique_keys)
	except OSError as error:
		raise ticket_error("cannot read the import file ({})".format(one_line(error)))
	except ValueError as error:
		raise ticket_error("the import file is not valid UTF-8 JSON ({})".format(one_line(error)))
	except (RecursionError, MemoryError) as error:
		raise ticket_error("the import file is nested too deeply or is too large to read ({})".format(
			type(error).__name__))
	if not isinstance(records, list):
		raise ticket_error("the import file must hold a JSON array of records, [{...}, ...]")
	return records


def is_timestamp(value):
	if not isinstance(value, str) or not timestamp_pattern.fullmatch(value):
		return False
	try:
		datetime.strptime(value, timestamp_format)
	except ValueError:
		return False
	return True


def normalized_link(item):
	"""A ticket link as --link-ticket would store it; anything that is not an id is left for the checks to name."""
	if not isinstance(item, str):
		return item
	try:
		return normalize_id(item)
	except ticket_error:
		return item


def import_ticket(record, ticket_id, now, schema, tags, known_ids):
	"""The ticket one record makes, and its problems as (record key, what is wrong) pairs.

	A record is an object. Required: summary, severity, owner (or owner_area), author. Optional: status
	(open), target (or target_patch; 'next'), tags ([]), body (""; CRLF becomes LF), links ({}; any of tickets,
	files, commits, each an array; a ticket link may be a bare number or lower case, as --link-ticket takes it,
	and may name a ticket of this batch), created (now), updated (created), id (must be the id assigned).
	created and updated are written as utc_now() writes them, and none may be after now, the time this run
	started. Any other key is a problem, and so is giving both names of a pair. summary and target are one line.
	"""
	if not isinstance(record, dict):
		return None, [("record", "expected an object, not {}".format(shown(record)))]
	problems = [(key, "unknown key") for key in record if key not in import_keys]
	# The key each ticket field was given under, so a problem names what the file says.
	keys = {}
	for field, names in import_aliases.items():
		given = [name for name in names if name in record]
		if len(given) > 1:
			problems.append((given[0], "given twice, as '{}' and as '{}'".format(given[0], given[1])))
		keys[field] = given[0] if given else names[0]
	for field in import_required:
		if keys.get(field, field) not in record:
			problems.append((keys.get(field, field), "missing"))
	if "id" in record and record["id"] != ticket_id:
		problems.append(("id", "expected {}, given {}: ids are assigned in input order, as `new` would".format(
			ticket_id, shown(record["id"]))))
	if problems:
		return None, problems
	created = record.get("created", now)
	updated = record.get("updated", created)
	# A date reported here is not reported again by the schema's pattern, and an updated that only repeats
	# created is not reported beside it.
	dated = []
	for key, value in (("created", created), ("updated", updated)):
		if key == "updated" and "updated" not in record:
			dated += ["updated"] if dated else []
		elif not is_timestamp(value):
			problems.append((key, "{} is not a UTC time written YYYY-MM-DDTHH:MM:SSZ".format(shown(value))))
			dated.append(key)
		elif value > now:
			problems.append((key, "{} is in the future (now is {})".format(value, now)))
	links = record.get("links", {})
	if isinstance(links, dict):
		# In link_kinds order, as `new` writes them; a kind the schema does not know is left for it to name.
		given = links
		links = {kind: given.get(kind, []) for kind in link_kinds}
		links.update({kind: value for kind, value in given.items() if kind not in links})
		if isinstance(links["tickets"], list):
			links["tickets"] = [normalized_link(item) for item in links["tickets"]]
	body = record.get("body", "")
	ticket = {
		"id": ticket_id,
		"summary": record["summary"],
		"status": record.get("status", "open"),
		"severity": record["severity"],
		"owner_area": record[keys["owner_area"]],
		"target_patch": record.get(keys["target_patch"], default_target_patch),
		"tags": record.get("tags", []),
		"author": record["author"],
		"created": created,
		"updated": updated,
		"links": links,
		"body": body.replace("\r\n", "\n") if isinstance(body, str) else body,
	}
	schema_passed = True
	for field, problem in line_break_errors(ticket):
		schema_passed = False
		problems.append((keys.get(field, field), problem))
	for error in schema_errors(schema, schema, ticket, ""):
		schema_passed = False
		# With where "", an error reads ".field: why" or ".links.files[0]: why".
		path, _, problem = error.lstrip(".").partition(": ")
		field = re.split(r"[.\[]", path, maxsplit=1)[0]
		if field not in dated:
			problems.append((keys.get(field, field) + path[len(field):], problem))
	if schema_passed:
		problems += store_errors(ticket, tags, known_ids)
	return ticket, problems


def ticket_bytes(ticket):
	"""The file's bytes, or the field that cannot be written as UTF-8 (half of a surrogate pair)."""
	try:
		return (json.dumps(ordered(ticket), indent=2, ensure_ascii=False) + "\n").encode("utf-8"), None
	except UnicodeEncodeError:
		for field, value in ticket.items():
			try:
				json.dumps(value, ensure_ascii=False).encode("utf-8")
			except UnicodeEncodeError:
				return None, field
		return None, "record"


def temp_path(ticket_id, kind):
	"""Where a ticket is written before it is moved into place: a name ticket_file_pattern does not match, so
	validate, list, the viewer and the hooks never read it. kind is the command: import, new or set."""
	return os.path.join(tickets_dir, "{}.{}-{}.tmp".format(ticket_id, kind, os.getpid()))


def when_not_busy(action, *paths):
	"""Run a file operation, again after a short wait while Windows reports the file in use by another process."""
	for attempt in range(busy_file_attempts):
		try:
			return action(*paths)
		except FileExistsError:
			raise
		except PermissionError:
			if attempt == busy_file_attempts - 1:
				raise
			time.sleep(busy_file_wait_seconds)


def place_new_file(temp, target, placed):
	"""Move temp to target, failing when target exists; target joins placed the moment it is ours."""
	if os.name == "nt":
		# On Windows a rename never replaces: it raises FileExistsError.
		when_not_busy(os.rename, temp, target)
		placed.append(target)
		return
	try:
		# Elsewhere a rename replaces silently, and a hard link is what fails on an existing name.
		os.link(temp, target)
	except FileExistsError:
		raise
	except OSError:
		# No hard links on this filesystem: check, then rename.
		if os.path.lexists(target):
			raise FileExistsError("{} already exists".format(os.path.basename(target)))
		os.rename(temp, target)
		placed.append(target)
		return
	placed.append(target)
	os.unlink(temp)


def remove_created(paths):
	"""Delete the files this run created; the names of any that could not be deleted."""
	left = []
	for path in paths:
		try:
			when_not_busy(os.unlink, path)
		except FileNotFoundError:
			pass
		except OSError:
			left.append(os.path.basename(path))
	return left


def import_leftovers():
	"""The names an import left in the tickets folder: its journal and its temporary tickets."""
	try:
		return sorted(name for name in os.listdir(tickets_dir) if import_leftover_pattern.fullmatch(name))
	except OSError:
		return []


def read_journal(name):
	"""An import's journal, or None when it does not read as one (cut off while it was being written, which is
	before the import wrote anything else). {pid, source, started, first, last, count, files: {id: sha256}}."""
	try:
		journal = read_json(os.path.join(tickets_dir, name))
	except (OSError, ValueError):
		return None
	if not isinstance(journal, dict) or not isinstance(journal.get("source"), str):
		return None
	files = journal.get("files")
	if not isinstance(files, dict) or not files:
		return None
	for ticket_id, digest in files.items():
		if not id_pattern.fullmatch(ticket_id) or not isinstance(digest, str) or not sha256_pattern.fullmatch(digest):
			return None
	return journal


def journal_ids(journal):
	return sorted(journal["files"], key=lambda ticket_id: int(ticket_id[len(id_prefix):]))


def batch_text(journal):
	ids = journal_ids(journal)
	return "{}..{} ({} records from {})".format(ids[0], ids[-1], len(ids), one_line(os.path.basename(journal["source"])))


def listed(names):
	return ", ".join(names[:shown_names]) + (", ..." if len(names) > shown_names else "")


def refuse_after_interrupted_import():
	"""`import` does not start while an earlier import's files are in the folder."""
	names = import_leftovers()
	if not names:
		return
	batches = []
	for name in names:
		journal = read_journal(name) if import_journal_pattern.fullmatch(name) else None
		if journal:
			placed = sum(1 for ticket_id in journal["files"] if os.path.lexists(ticket_path(ticket_id)))
			batches.append(" Its batch is {}, of which {} ticket file(s) are in the store.".format(batch_text(journal), placed))
	raise ticket_error("an earlier import was interrupted, or another import is running now: .claude/tickets holds {} "
		"of its file(s) ({}).{} Once no import is running, run `tickets.py import --abort-interrupted` to remove what "
		"it left, then import again".format(len(names), listed(names), "".join(batches)))


def file_digest(path):
	with open(path, "rb") as handle:
		return hashlib.sha256(handle.read()).hexdigest()


def delete_listed(paths):
	for path in paths:
		try:
			when_not_busy(os.unlink, path)
		except FileNotFoundError:
			pass
		except OSError as error:
			raise ticket_error("could not delete {} ({}); when nothing holds it, run --abort-interrupted "
				"again".format(os.path.basename(path), one_line(error)))


def abort_interrupted():
	"""Remove what a killed import left, by its journal: the batch's ticket files that still hold exactly the bytes
	the import wrote (sha256, recorded in the journal), its temporary files, then the journal. Nothing else.

	A ticket file of the batch's ids with other content is kept and named: it was changed since (`set`), or
	another writer filed it under an id the import had not reached. When every ticket of the batch is in the
	store and no temporary file is left, the import had finished but for removing its journal: the tickets are
	kept. A journal that does not read was cut off before the import wrote any ticket: only temporary files go.
	"""
	names = import_leftovers()
	if not names:
		raise ticket_error("no interrupted import: .claude/tickets holds no *.import-*.tmp file")
	covered = set()
	for name in names:
		match = import_journal_pattern.fullmatch(name)
		if not match:
			continue
		covered.add(name)
		suffix = ".import-{}.tmp".format(match.group(1))
		journal = read_journal(name)
		if journal is None:
			temps = [other for other in names if other.endswith(suffix) and id_pattern.fullmatch(other[:-len(suffix)])]
			covered.update(temps)
			delete_listed([os.path.join(tickets_dir, other) for other in temps + [name]])
			print("removed a journal that does not read ({}) and {} temporary file(s); the import it belongs to had "
				"placed no ticket".format(name, len(temps)))
			continue
		ids = journal_ids(journal)
		temps = [ticket_id + suffix for ticket_id in ids if ticket_id + suffix in names]
		covered.update(temps)
		present = [ticket_id for ticket_id in ids if os.path.lexists(ticket_path(ticket_id))]
		if len(present) == len(ids) and not temps:
			delete_listed([os.path.join(tickets_dir, name)])
			print("the interrupted import had placed all of {}; kept them and removed its journal".format(batch_text(journal)))
			continue
		try:
			ours = [ticket_id for ticket_id in present if file_digest(ticket_path(ticket_id)) == journal["files"][ticket_id]]
		except OSError as error:
			raise ticket_error("could not read a ticket of the batch ({}); nothing was removed".format(one_line(error)))
		kept = [ticket_id for ticket_id in present if ticket_id not in ours]
		# The journal goes last: a run that stops part-way can be run again.
		delete_listed([ticket_path(ticket_id) for ticket_id in reversed(ours)])
		delete_listed([os.path.join(tickets_dir, other) for other in temps + [name]])
		print("removed {} ticket(s){} and {} temporary file(s) of the interrupted import {}".format(len(ours),
			" {}..{}".format(ours[0], ours[-1]) if ours else "", len(temps), batch_text(journal)))
		if kept:
			print("kept {} ticket(s) that differ from what the import wrote, changed or filed since: {}; run validate".format(
				len(kept), listed(kept)))
	orphans = [name for name in names if name not in covered]
	if orphans:
		delete_listed([os.path.join(tickets_dir, name) for name in orphans])
		print("removed {} temporary file(s) no journal covers: {}".format(len(orphans), listed(orphans)))
	return 0


def write_import(batch, source):
	"""Write every (ticket id, bytes) of the batch, or none: a journal first, then each ticket to a temporary name,
	then each moved into place in order, then the journal removed. Never replaces a file. On any failure, and on
	Ctrl+C, what this run created is deleted again. A killed process cannot do that: its journal stays, naming
	the batch (ids, and the sha256 of each file it writes), for refuse_after_interrupted_import and
	abort_interrupted."""
	journal = os.path.join(tickets_dir, "journal.import-{}.tmp".format(os.getpid()))
	record = {"pid": os.getpid(), "source": os.path.basename(source), "started": utc_now(), "first": batch[0][0],
		"last": batch[-1][0], "count": len(batch), "files": {ticket_id: hashlib.sha256(data).hexdigest() for ticket_id, data in batch}}
	journal_ours = False
	temps = []
	placed = []
	try:
		handle = open(journal, "x", encoding="utf-8", newline="\n")
		journal_ours = True
		with handle:
			handle.write(json.dumps(record, indent=1) + "\n")
			handle.flush()
			os.fsync(handle.fileno())
		for ticket_id, data in batch:
			if os.path.lexists(ticket_path(ticket_id)):
				raise ticket_error("{}.json already exists (another writer took the id)".format(ticket_id))
			temp = temp_path(ticket_id, "import")
			handle = open(temp, "xb")
			temps.append(temp)
			with handle:
				handle.write(data)
		for (ticket_id, data), temp in zip(batch, temps):
			try:
				place_new_file(temp, ticket_path(ticket_id), placed)
			except FileExistsError:
				raise ticket_error("{}.json already exists (another writer took the id)".format(ticket_id))
		when_not_busy(os.unlink, journal)
	except BaseException as error:
		left = remove_created(temps + placed)
		if not left and journal_ours:
			# The journal stays while any file of the batch does, so --abort-interrupted can finish the job.
			left = remove_created([journal])
		if not isinstance(error, (OSError, ticket_error)):
			raise
		if left:
			raise ticket_error("import failed: {}; rolling back could not delete {} of the batch's files ({}); when "
				"nothing holds them, run `tickets.py import --abort-interrupted`".format(one_line(error), len(left), listed(left)))
		raise ticket_error("import failed: {}; rolled back, no ticket of the batch was kept".format(one_line(error)))


def command_import(args):
	if args.abort_interrupted:
		if args.file is not None or args.dry_run:
			raise ticket_error("--abort-interrupted takes no file and no --dry-run")
		return abort_interrupted()
	if args.file is None:
		raise ticket_error("import needs a file: import <file.json> [--dry-run], or import --abort-interrupted")
	refuse_after_interrupted_import()
	records = read_import_file(args.file)
	if not records:
		print("OK: 0 records")
		return 0
	# Dates are compared with the time this run started.
	now = utc_now()
	schema = read_json(schema_path)
	try:
		tags = load_tags()
	except (OSError, ValueError) as error:
		raise ticket_error("tags.json: unreadable ({})".format(one_line(error)))
	if not isinstance(tags, dict):
		raise ticket_error("tags.json: expected an object of tag name -> {color, description}")
	# The store itself first, as `validate` checks it: a link into it must lead to a ticket that reads.
	_, store_problems = validate_all()
	if store_problems:
		raise ticket_error("the store has {} problem(s); run validate and fix them first".format(len(store_problems)))
	# The ids `new` would give, one after another: next_id()'s number, then +1 each.
	names = ticket_files()
	number = max([int(ticket_file_pattern.fullmatch(name).group(1)) for name in names] + [first_ticket_number - 1])
	ids = [id_prefix + str(number + offset).zfill(id_digits) for offset in range(1, len(records) + 1)]
	known_ids = {name[:-len(".json")] for name in names} | set(ids)
	batch = []
	failures = []
	failed_records = 0
	for index, (record, ticket_id) in enumerate(zip(records, ids)):
		ticket, problems = import_ticket(record, ticket_id, now, schema, tags, known_ids)
		if not problems:
			data, field = ticket_bytes(ticket)
			if data is None:
				problems = [(field, "holds text that cannot be written as UTF-8 (half of a surrogate pair)")]
			else:
				batch.append((ticket_id, data))
		if problems:
			failed_records += 1
		for field, problem in problems:
			failures.append("FAIL record {} ({}): {}: {}".format(index, ticket_id, shown_key(field), problem))
	for failure in failures[:import_shown_failures]:
		line = ascii_text(one_line(failure))
		print(line if len(line) <= import_failure_width else line[:import_failure_width - 3] + "...")
	if len(failures) > import_shown_failures:
		print("... {} more not shown".format(len(failures) - import_shown_failures))
	if failures:
		print("{} problem(s) in {} of {} record(s); nothing written".format(len(failures), failed_records, len(records)))
		return 1
	if args.dry_run:
		print("OK: {} records valid; would create {}..{}".format(len(records), ids[0], ids[-1]))
		return 0
	write_import(batch, args.file)
	print("imported {} tickets {}..{}".format(len(records), ids[0], ids[-1]))
	return 0


def build_parser():
	schema = read_json(schema_path)
	enum_of = lambda field: schema["properties"][field]["enum"]
	parser = argparse.ArgumentParser(description="{} ticket store (.claude/tickets).".format(ascii_text(config["store_name"])))
	commands = parser.add_subparsers(dest="command", required=True)

	def add_links(sub):
		sub.add_argument("--link-ticket", action="append", help="another ticket id (repeatable)")
		sub.add_argument("--link-file", action="append", help="repo path or path:line (repeatable)")
		sub.add_argument("--link-commit", action="append", help="commit hash (repeatable)")

	new = commands.add_parser("new", help="create a ticket with the next id")
	new.add_argument("--summary", required=True)
	new.add_argument("--severity", required=True, choices=enum_of("severity"))
	new.add_argument("--owner", required=True, choices=enum_of("owner_area"))
	new.add_argument("--author", required=True, choices=enum_of("author"))
	new.add_argument("--status", default="open", choices=enum_of("status"))
	new.add_argument("--target", default=default_target_patch)
	new.add_argument("--tags", help="comma-separated tag names from tags.json")
	new.add_argument("--body-file", help="markdown file for the body, or - for stdin")
	add_links(new)
	new.set_defaults(handler=command_new)

	change = commands.add_parser("set", help="change fields of a ticket (bumps updated)")
	change.add_argument("id")
	change.add_argument("--summary")
	change.add_argument("--status", choices=enum_of("status"))
	change.add_argument("--severity", choices=enum_of("severity"))
	change.add_argument("--owner", choices=enum_of("owner_area"))
	change.add_argument("--author", choices=enum_of("author"))
	change.add_argument("--target")
	change.add_argument("--tags", help="replace all tags (comma-separated)")
	change.add_argument("--add-tag", help="comma-separated tags to add")
	change.add_argument("--remove-tag", help="comma-separated tags to remove")
	body_source = change.add_mutually_exclusive_group()
	body_source.add_argument("--body-file", help="replace the body from a markdown file, or - for stdin")
	body_source.add_argument("--append-body-file", help="append a markdown file (or - for stdin) to the body")
	add_links(change)
	change.set_defaults(handler=command_set)

	listing = commands.add_parser("list", help="list tickets, filtered")
	listing.add_argument("--status", help="comma-separated statuses")
	listing.add_argument("--active", action="store_true", help="open, in_progress, in_review and blocked only")
	listing.add_argument("--severity", help="comma-separated severities")
	listing.add_argument("--owner", help="comma-separated owner areas")
	listing.add_argument("--target", help="target patch")
	listing.add_argument("--tag", help="comma-separated tags; a ticket must carry all of them")
	listing.add_argument("--text", help="substring of summary or body")
	listing.set_defaults(handler=command_list)

	show = commands.add_parser("show", help="print one ticket")
	show.add_argument("id")
	show.set_defaults(handler=command_show)

	validate = commands.add_parser("validate", help="check every ticket; non-zero exit on a problem")
	validate.set_defaults(handler=command_validate)

	importing = commands.add_parser("import", help="create many tickets from a JSON file, all or none",
		description="Create one ticket per record of a JSON array, in input order, with the next ids. The store "
			"and every record are validated first, and nothing is written unless all pass. A record: summary, "
			"severity, owner, author (required); status, target, tags, body, links {tickets, files, commits}, "
			"created, updated, id (optional). created and updated are UTC, written YYYY-MM-DDTHH:MM:SSZ, and not "
			"in the future; a ticket link may name a ticket of the same file. A failure or Ctrl+C part-way removes "
			"what the run wrote. After a killed import, the next one refuses to start until --abort-interrupted "
			"has removed what it left.")
	importing.add_argument("file", nargs="?", help="a UTF-8 JSON file holding an array of records")
	importing.add_argument("--dry-run", action="store_true", help="validate and print the id range; write nothing")
	importing.add_argument("--abort-interrupted", action="store_true", help="remove what a killed import left, by "
		"its journal: its temporary files and the tickets it placed that are unchanged since; takes no file")
	importing.set_defaults(handler=command_import)
	return parser


def main():
	args = build_parser().parse_args()
	try:
		result = args.handler(args)
	except ticket_error as error:
		print("ERROR " + ascii_text(str(error)))
		return 1
	return result or 0


if __name__ == "__main__":
	sys.exit(main())
