# Region resources

`memory/region.hpp` provides `scratch_resource` and `flow_resource`, both
`memory_resource` implementations over caller-owned writable storage. The
backing span and resource must outlive all allocations and dependencies.
The owner serializes allocation, deallocation, retain, rewind and reset.
Dependency tokens may be released on other threads; their release synchronizes
with a successful owner-side reclamation check. Only the owner may acquire new
tokens, so no new dependency can appear during that check. Equality is identity. Region operations do not allocate. Atomic dependency operations may use
implementation-provided synchronization. `allocate` throws `std::bad_alloc` on failure; `try_allocate` returns
null for exhaustion, invalid alignment, or an unrepresentable request. A
zero-size allocation consumes one byte. Matching deallocation must occur once,
after object destruction and all references to that allocation have ended.
Deallocation does not reclaim space or allocate.

`mark` captures the resource, offset and generation. `rewind` rejects a foreign
or stale mark, any outstanding allocation, or a retained flow dependency.
Successful rewind invalidates all marks. `reset` has the same lifetime
conditions and invalidates marks. Both return false without changing state on
failure. Generation exhaustion also causes failure. This conservative rule
requires even allocations before a mark to be deallocated before rewind.
No automatic reset or destructor tracking occurs; task completion alone is
insufficient.

`flow_resource::retain` returns a movable dependency token. Each operation,
cancellation handler, callback and external reference that can access region
storage must hold a token until it has completed all access. Transfer or create
a token for a callback before releasing the operation token; cancellation
must retain its token until its handler and any callbacks finish. `reset` or
destruction of a token releases its dependency. The resource must outlive all
tokens. Only after all such dependencies and allocations have ended can the
region be reset or rewound. These obligations are caller-enforced; omitting a
token or deallocating before destruction is a contract violation.
