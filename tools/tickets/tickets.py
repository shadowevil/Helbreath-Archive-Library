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

<CLI_DIR> is this file's folder (src/tools/tickets or tools/tickets). The repository root is the
nearest folder at or above it that holds .claude/tickets/config.json, whose keys set the project's
values (id_prefix and store_name are required; see load_config).

Stdlib only. Console output is ASCII (show re-encodes a body with errors replaced); files are read
and written as UTF-8 with LF line endings.
"""

import argparse
import json
import os
import re
import sys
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


def utc_now():
	return datetime.now(timezone.utc).replace(microsecond=0).strftime("%Y-%m-%dT%H:%M:%SZ")


def read_json(path):
	with open(path, "r", encoding="utf-8") as handle:
		return json.load(handle)


def ordered(ticket):
	result = {name: ticket[name] for name in field_order if name in ticket}
	for name in ticket:
		if name not in result:
			result[name] = ticket[name]
	return result


def write_ticket(ticket):
	path = ticket_path(ticket["id"])
	text = json.dumps(ordered(ticket), indent=2, ensure_ascii=False) + "\n"
	with open(path, "w", encoding="utf-8", newline="\n") as handle:
		handle.write(text)
	return path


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


def ticket_errors(ticket, schema, tags, known_ids, file_name=None):
	where = file_name or ticket.get("id", "?")
	errors = schema_errors(schema, schema, ticket, where)
	if errors:
		return errors
	# The schema accepts any prefix (it is shared by every project); the store takes only its own.
	if not id_pattern.fullmatch(ticket["id"]):
		errors.append("{}: id {} does not start with this store's prefix {} (config.json id_prefix)".format(
			where, ticket["id"], id_prefix))
	if file_name and file_name != ticket["id"] + ".json":
		errors.append("{}: file name does not match id {}".format(where, ticket["id"]))
	for tag in ticket["tags"]:
		if tag not in tags:
			errors.append("{}: unknown tag '{}' (define it in tags.json)".format(where, one_line(tag)))
	for linked in ticket["links"]["tickets"]:
		if not id_pattern.fullmatch(linked):
			errors.append("{}: ticket link {} does not start with this store's prefix {} (config.json id_prefix)".format(
				where, linked, id_prefix))
		elif linked == ticket["id"]:
			errors.append("{}: links to itself".format(where))
		elif linked not in known_ids:
			errors.append("{}: dangling ticket link {}".format(where, linked))
	if ticket["updated"] < ticket["created"]:
		errors.append("{}: updated is earlier than created".format(where))
	return errors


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
	check_before_write(ticket)
	write_ticket(ticket)
	print("created {} - {}".format(ticket["id"], ascii_text(ticket["summary"])))


def command_set(args):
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
