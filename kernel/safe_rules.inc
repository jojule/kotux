// SPDX-License-Identifier: GPL-2.0-only
// Shared by the kernel and its unit test. Names are bytes. Check all rules once,
// before anything uses the directory.
static bool safe_rules_valid(const char *p, size_t left)
{
	if (!left || left > KOTUX_SAFE_RULE_BYTES)
		return false;
	while (left) {
		struct kotux_safe_rule r;
		size_t n;

		if (left < sizeof(r))
			return false;
		memcpy(&r, p, sizeof(r));
		n = r.prefix + r.suffix;
		if (r.pattern > 1 || r.reserved || (!r.pattern && r.suffix) || !n || n > NAME_MAX ||
		    left - sizeof(r) < n)
			return false;
		p += sizeof(r);
		if (memchr(p, '/', n) || memchr(p, 0, n) ||
		    (!r.pattern && p[0] == '.' && (n == 1 || (n == 2 && p[1] == '.'))))
			return false;
		p += n;
		left -= sizeof(r) + n;
	}
	return true;
}

static bool safe_matches(const char *p, size_t left, const char *name, size_t len)
{
	if ((len == 1 && name[0] == '.') || (len == 2 && name[0] == '.' && name[1] == '.'))
		return false;
	while (left) {
		struct kotux_safe_rule r;
		size_t n;

		memcpy(&r, p, sizeof(r));
		p += sizeof(r);
		n = r.prefix + r.suffix;
		if ((r.pattern ? len >= n : len == n) && !memcmp(p, name, r.prefix) &&
		    !memcmp(p + r.prefix, name + len - r.suffix, r.suffix))
			return true;
		p += n;
		left -= sizeof(r) + n;
	}
	return false;
}
