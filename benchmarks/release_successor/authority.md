# Offline authority validation

`authority.validate_authority` takes exact trust, request and decision bytes,
independently authenticated trust SHA-256, independently selected mode and
phase, and a trusted Unix epoch nanosecond clock. It returns `None` on success
and raises `InvalidAuthority` on rejection. Success is an offline signature and
binding check only; it is not permission to dispatch or proof of lab, store,
reservation, manifest, plan, cohort, qualification, or evidence validity.
Callers must validate those records and the request attempts against their
independently resolved inputs. For qualification and evidence acceptance the
caller must also bind the supplied request to the selected phase and its inputs;
the envelope phase alone does not do that. Enrollment, revocation, key custody,
clock trust and independently authenticating the trust pin are operational
responsibilities outside this module. Reissue decisions after request changes.

The verifier uses the host `/usr/bin/openssl` executable with fixed arguments,
private temporary files, DER Ed25519 public keys, and no shell. It requires an
OpenSSL installation supporting Ed25519 `pkeyutl -verify -rawin`; absence or
verification failure rejects the records. The executable and system providers
must be provisioned and protected by the host operator. No dependency is
fetched or vendored. See the [OpenSSL pkeyutl documentation](https://docs.openssl.org/3.5/man1/openssl-pkeyutl/),
[RFC 8032](https://www.rfc-editor.org/rfc/rfc8032), and
[RFC 8410](https://www.rfc-editor.org/rfc/rfc8410). Synthetic trust is accepted
only when the independent caller explicitly selects synthetic mode; the module
has no dispatcher and must not be used to authorize one.

Run the focused tests with:

```sh
python3 -B -m unittest discover -s benchmarks/release_successor -p test_authority.py
```

`evidence_acceptance.validate` composes fresh evidence-acceptance decisions
with the independently pinned exact original pre-capture request, selected
phase manifest, and evidence index. The original request must have been
validated at operation time; its decisions do not need to remain current. The
caller independently authenticates the original request pin, resolves every
index path and supplies the ordered descriptor digests. This check does not
validate custody state, audit evidence, score a release, or authorize dispatch.
It is a stateless check, so a successful check can be repeated; one-use
custody is a separate responsibility.

`composition.validate_real_metadata` checks the same offline request and
signature bindings for independently designated real-mode trust, including
the phase manifest's pin to the exact supplied v2 manifest bytes. Its caller
must independently authenticate the trust hash, conditions hash and both
real key IDs, ensure those keys are separately controlled and exclude test
keys, supply the independently derived ordered cells and trusted frozen scorer,
and independently validate the build receipt against actual artifacts before
supplying its build identity. The function validates the phase manifest and
each native score plan against that identity and the exact request plan bytes.
This does not qualify the plans or prove artifact execution. The ordered block
digests supplied to it are independently published pre-capture commitments;
matching them is not an audit of captured effective work. It returns no
readiness verdict or authority, does not inspect a store or open sealed
inputs, and cannot dispatch. Only the synthetic interface can claim a store.

`capture_binding.bind` is a pure per-cell cross-check for the replay caller.
It requires the exact previously validated reservation bytes and independently
authenticated reservation, phase-manifest and build-receipt pins and candidate
identity. Both decisions must already have authenticated those inputs. The
caller must separately validate the build receipt, supply trusted custody
observations and an independently trusted boot identity, and pass the returned
scope to replay. It does not validate signatures, reservation timing, custody,
isolation or execution; it does not compare monotonic observations to wall
clock times. Synthetic authority and observations remain test-only and cannot
be promoted to real authority.

The current contract requires a phase reservation with a TCP cell to use the
private network, while non-TCP capture scopes must use `none` and also match
the reservation. A mixed phase therefore fails this strict per-cell binding for
non-TCP cells. No network projection is assumed; resolving that conflict
requires a contract decision before such a phase can pass.
