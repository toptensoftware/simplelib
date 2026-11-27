#pragma once

#include <stdlib.h>

#include "../Core/Compare.h"

namespace SimpleLib
{

// CowListWops<T> ("with operations") - a copy-on-write vector for the
// specific UI-thread/audio-thread hand-off pattern used throughout
// Cantabile's execution graph. This is NOT a general purpose thread-safe
// container - it has exactly one intended usage pattern and relies on that
// pattern for its correctness:
//
//   - Exactly one "writer" thread (normally the UI thread) calls Add/InsertAt/
//     RemoveAt/Move/Remove to mutate the vector. These calls are NOT
//     thread-safe with respect to each other - they must all come from the
//     same thread, one at a time.
//
//   - Exactly one "reader" thread (normally the audio thread) calls
//     GetSnapshot() once per audio cycle to obtain the current, immutable
//     state of the vector as a CowListWopsSnapshot<T>. GetSnapshot() must
//     likewise only ever be called from that one thread - it is not safe to
//     call it concurrently from two threads.
//
// GetSnapshot() returns a reference to an internally owned snapshot object.
// That reference is only valid until the NEXT call to GetSnapshot() (the
// previous snapshot is deleted at that point) - don't hold onto it across
// cycles.
//
// Each snapshot exposes three views:
//   - GetCount()/GetAt(i)           - the full current contents, in order.
//   - GetInsertedCount()/GetInsertedItem(i) - items added since the reader's
//                                     previous snapshot.
//   - GetDeletedCount()/GetDeletedItem(i)   - items removed since the
//                                     reader's previous snapshot.
//
// StartUpdate()/EndUpdate() let the writer group several mutating calls
// (Add/InsertAt/RemoveAt/Move, in any combination) into a single unit that
// becomes visible to the reader all at once. Without them, each mutating
// call publishes its own complete snapshot immediately - correct in
// isolation, but it means a GetSnapshot() that lands between two of those
// calls (the reader thread is running concurrently, so this is possible at
// any time) sees a torn, partially-applied batch. Calls nest - only the
// outermost StartUpdate()/EndUpdate() pair actually defers/publishes.
//
// The inserted/deleted lists are a SET of items, not a log of operations:
// they tell you *which* objects were added or removed since the last
// snapshot, not the order, count, or interleaving of the Insert/Remove/Move
// calls that produced them, and not their position/index. In particular:
//   - If the same logical slot is inserted into and then removed from again
//     before the reader ever takes a snapshot, neither shows up at all (they
//     cancel out - see the reconciliation step in GetSnapshot()).
//   - Move() never appears in the inserted/deleted lists at all - a
//     reordering only shows up as a different item order in the full
//     GetAt() view.
// This is sufficient for identity-based bookkeeping (e.g. registering/
// revoking precedents for objects that came and went), but this class
// cannot be used to replay a positional edit history.
//
// If you don't need the inserted/deleted tracking, use CowList<T> instead -
// it has the same functionality minus this bookkeeping, and doesn't require
// T to be == comparable.
//
// Threading note: the writer reads fields directly off the previously
// "pending" snapshot object (to build the next merged one) while the reader
// may concurrently take that same object via GetSnapshot() and mutate it
// in-place during reconciliation. This is only race-free because of how
// StorePendingSnapshot's compare-exchange result is used: a successful CAS
// proves the reader could not yet have touched the object, and a failed CAS
// discards the writer's copy before its counts are ever consulted. That
// argument depends entirely on the strict single-writer/single-reader
// pattern above - it does not generalize to any other usage, so don't reuse
// this class outside that pattern without re-deriving the proof.
//
// Freeing note: GetSnapshot() runs on the audio thread and must not call
// into the heap allocator. So rather than deleting the outgoing m_current
// there, it's handed off to a single-slot "retired" pointer, which the
// writer thread frees off at the start of its next mutating call. A single
// slot (rather than a queue) is enough: a second retirement can only ever
// happen after the writer has produced another pending snapshot, and every
// mutating call reclaims the slot before doing anything else - so the slot
// is always empty again well before it could be needed a second time.
//
// T must be trivially copyable (this is enforced by a static_assert) -
// CowListWops is designed for small POD types / raw pointers, not owning
// objects. T must also be == comparable, since the cancel-out reconciliation
// in GetSnapshot() needs it unconditionally (Find/IndexOf/Remove require it
// too, but only if actually called).

template <typename T>
class CowListWops;

template <typename T>
class CowListWopsSnapshot
{
public:
	int GetCount() const
	{
		return count;
	}

	T GetAt(int index) const
	{
		assert(index >= 0 && index < count);
		return data[index];
	}

	T operator[] (int index) const
	{
		return GetAt(index);
	}

	int GetInsertedCount() const
	{
		return insertedCount;
	}

	T GetInsertedItem(int index) const
	{
		assert(index >= 0 && index < insertedCount);
		return data[count + index];
	}

	int GetDeletedCount() const
	{
		return deletedCount;
	}

	T GetDeletedItem(int index) const
	{
		assert(index >= 0 && index < deletedCount);
		return data[count + insertedRoom + index];
	}


private:
	CowListWopsSnapshot(int count, int inserted, int deleted) :
		count(count),
		insertedCount(inserted),
		insertedRoom(inserted),
		deletedCount(deleted),
		deletedRoom(deleted)
	{
		data = (T*)malloc(sizeof(T) * (count + insertedRoom + deletedRoom));
	}

	~CowListWopsSnapshot()
	{
		free(data);
	}

	// Intrusive link for the writer-reclaimed retirement stack (see
	// CowListWops::m_retired) - GetSnapshot()'s own retire step isn't atomic
	// (there's reconciliation work between consuming `pending` and actually
	// retiring m_current), so an arbitrary number of writer mutating calls
	// can complete in that window before the writer gets a chance to
	// reclaim. m_retired must therefore be able to hold more than one
	// outstanding retirement, not just the most recent.
	CowListWopsSnapshot<T>* next = nullptr;

	T* GetItemBuffer()
	{
		return data;
	}

	T* GetInsertedBuffer()
	{
		return data + count;
	}

	T* GetDeletedBuffer()
	{
		return data + count + insertedRoom;
	}

	void ClearModifications()
	{
		insertedCount = 0;
		deletedCount = 0;
	}

	void TrimFromDeleted(int index)
	{
		assert(index >= 0 && index < deletedCount);

		T* delBuffer = GetDeletedBuffer();
		delBuffer[index] = delBuffer[deletedCount - 1];
		deletedCount--;
	}

	// Only ever called from GetSnapshot()'s reconciliation step.
	bool TrimFromInserted(T item)
	{
		T* insBuffer = GetInsertedBuffer();
		for (int i = 0; i < insertedCount; i++)
		{
			if (insBuffer[i] == item)
			{
				// Move the last inserted item into this slot
				insBuffer[i] = insBuffer[insertedCount - 1];
				insertedCount--;
				return true;
			}
		}
		return false;
	}

	int count;
	int insertedCount;
	int insertedRoom;
	int deletedCount;
	int deletedRoom;
	T* data;

	friend class CowListWops<T>;
};

template <typename T>
class CowListWops
{
	static_assert(std::is_trivially_copyable_v<T>,
		"T must be trivially copyable for use in CowListWops");

public:
	CowListWops(int initialCapacity = 16, int growCapacity = 16)
	{
		m_iInitialCapacity = initialCapacity;
		m_iGrowCapacity = growCapacity;
		m_pData = NULL;
		m_iCapacity = 0;
		m_iCount = 0;
		m_pending.Set(nullptr);
		m_retired.Set(nullptr);
		m_current = new CowListWopsSnapshot<T>(0, 0, 0);
		m_pBatchBaseline = nullptr;
		m_bBatchDirty = false;
		m_pBatchInserted = NULL;
		m_iBatchInsertedCount = 0;
		m_iBatchInsertedCapacity = 0;
		m_pBatchDeleted = NULL;
		m_iBatchDeletedCount = 0;
		m_iBatchDeletedCapacity = 0;
		m_iUpdateDepth = 0;
	}

	~CowListWops()
	{
		Reset();
		delete m_current;
		free(m_pBatchInserted);
		free(m_pBatchDeleted);
	}

	// Must not be called while a StartUpdate()/EndUpdate() batch is open -
	// there's no sensible way to reconcile an in-progress batch with a reset.
	void Reset()
	{
		assert(m_iUpdateDepth == 0);
		Clear();
		free(m_pData);
		m_pData = NULL;
		m_iCapacity = 0;
		m_iCount = 0;
		delete m_pending.Set(nullptr);
		ReclaimRetired();
		delete m_current;
		m_current = new CowListWopsSnapshot<T>(0, 0, 0);
	}

	// Frees whatever snapshot(s) GetSnapshot() retired on the reader thread
	// since our last mutating call. Must run on the writer thread, at the
	// start of every mutating operation, before anything else.
	//
	// m_retired is a lock-free stack (Treiber stack), not a single slot:
	// GetSnapshot()'s retire step isn't atomic (there's reconciliation work
	// between consuming `pending` and actually pushing the retired
	// m_current), so an arbitrary number of writer mutating calls can run to
	// completion in that window, each finding nothing here yet. Whichever
	// writer call runs after the reader's retirement(s) finally land must be
	// able to reclaim all of them, not just the most recent one.
	void ReclaimRetired()
	{
		CowListWopsSnapshot<T>* node = m_retired.Set(nullptr);
		while (node)
		{
			CowListWopsSnapshot<T>* next = node->next;
			delete node;
			node = next;
		}
	}

	void Clear()
	{
		m_iCount = 0;
	}

	// Ensure allocated capacity is at least `capacity` (does not shrink).
	// Returns false, leaving the buffer and capacity unchanged, if the
	// allocation fails
	bool SetCapacity(int capacity)
	{
		if (capacity <= m_iCapacity)
			return true;

		T* newData = (T*)realloc(m_pData, sizeof(T) * capacity);
		if (!newData)
			return false;
		m_pData = newData;
		m_iCapacity = capacity;
		return true;
	}

	int Add(const T& val)
	{
		return InsertAt(m_iCount, val);
	}

	int InsertAt(int iPosition, const T& val)
	{
		assert(iPosition >= 0);
		assert(iPosition <= GetCount());

		// Suppressed during a batch - see StartUpdate()
		if (m_iUpdateDepth == 0)
			ReclaimRetired();

		// Grow? A failed grow only matters if there's no room left for this
		// item, in which case nothing has changed and the insert fails
		if (m_iCount + 1 >= m_iCapacity)
		{
			if (!SetCapacity(m_iCount == 0 ? m_iInitialCapacity : m_iCapacity + m_iGrowCapacity) && m_iCount >= m_iCapacity)
				return -1;
		}

		// Mid-batch the item is also recorded in the batch's inserted list,
		// so make room there first too: a failure then changes nothing
		if (m_iUpdateDepth != 0 && !EnsureBatchCapacity(m_pBatchInserted, m_iBatchInsertedCapacity, m_iBatchInsertedCount + 1))
			return -1;

		// Shuffle memory
		if (iPosition < m_iCount)
			memmove(m_pData + iPosition + 1, m_pData + iPosition, (m_iCount - iPosition) * sizeof(T));

		// Store value
		m_pData[iPosition] = val;

		// Update count
		m_iCount++;

		// Update snapshot
		if (m_iUpdateDepth == 0)
		{
			CowListWopsSnapshot<T>* pending = m_pending.Get();
			CowListWopsSnapshot<T>* newSnapshot = BuildSnapshot(pending, &val, 1, nullptr, 0);
			StorePendingSnapshot(newSnapshot, pending, &val, 1, nullptr, 0);
		}
		else
		{
			AppendBatchInserted(val);
			m_bBatchDirty = true;
		}

		return iPosition;
	}

	// Returns false, leaving the list unchanged, if it's mid-batch and
	// there's no memory to record the removal in the batch's deleted list
	bool RemoveAt(int iPosition)
	{
		assert(iPosition >= 0);
		assert(iPosition < GetCount());

		// Suppressed during a batch - see StartUpdate()
		if (m_iUpdateDepth == 0)
			ReclaimRetired();
		else if (!EnsureBatchCapacity(m_pBatchDeleted, m_iBatchDeletedCapacity, m_iBatchDeletedCount + 1))
			return false;

		// Capture deleted value
		T val = GetAt(iPosition);

		// Shuffle memory
		if (iPosition < GetCount() - 1)
			memmove(m_pData + iPosition, m_pData + iPosition + 1, (m_iCount - iPosition - 1) * sizeof(T));

		// Update count
		m_iCount--;

		// Update snapshot
		if (m_iUpdateDepth == 0)
		{
			CowListWopsSnapshot<T>* pending = m_pending.Get();
			CowListWopsSnapshot<T>* newSnapshot = BuildSnapshot(pending, nullptr, 0, &val, 1);
			StorePendingSnapshot(newSnapshot, pending, nullptr, 0, &val, 1);
		}
		else
		{
			AppendBatchDeleted(val);
			m_bBatchDirty = true;
		}
		return true;
	}

	void Move(int iFrom, int iTo)
	{
		assert(iFrom >= 0 && iFrom < GetCount());
		assert(iTo >= 0 && iTo < GetCount());

		// Redundant?
		if (iFrom == iTo)
			return;

		// Suppressed during a batch - see StartUpdate()
		if (m_iUpdateDepth == 0)
			ReclaimRetired();

		T temp = m_pData[iFrom];
		if (iTo < iFrom)
		{
			memmove(m_pData + iTo + 1, m_pData + iTo, (iFrom - iTo) * sizeof(T));
		}
		else
		{
			memmove(m_pData + iFrom, m_pData + iFrom + 1, (iTo - iFrom) * sizeof(T));
		}
		m_pData[iTo] = temp;

		// Update snapshot. Move never touches the inserted/deleted lists,
		// but the item order changed so a fresh snapshot still needs to be
		// published (or, mid-batch, still needs to mark the batch dirty).
		if (m_iUpdateDepth == 0)
		{
			CowListWopsSnapshot<T>* pending = m_pending.Get();
			CowListWopsSnapshot<T>* newSnapshot = BuildSnapshot(pending, nullptr, 0, nullptr, 0);
			StorePendingSnapshot(newSnapshot, pending, nullptr, 0, nullptr, 0);
		}
		else
		{
			m_bBatchDirty = true;
		}
	}

private:
	struct sort_ctx_s
	{
		int (*callback)(T a, T b, void* user);
		void* user;
	};

#ifdef _MSC_VER
	static int sort_function_s(void* pvctx, const void* a, const void* b)
#else
	static int sort_function_s(const void* a, const void* b, void* pvctx)
#endif
	{
		sort_ctx_s& ctx = *(sort_ctx_s*)pvctx;
		return ctx.callback(*(T*)a, *(T*)b, ctx.user);
	}

public:
	// Sorts the list in place using `callback`. Like Move(), this reorders
	// items without touching the inserted/deleted lists, so it's wrapped in
	// a batch (StartUpdate/EndUpdate) rather than hand-rolling the
	// dirty-marking/publish logic Move() uses directly - a sort touches the
	// whole array, not a single pair of slots, so there's no cheaper
	// single-call path worth special-casing here.
	void Sort(int (*callback)(T a, T b, void* user), void* user)
	{
		StartUpdate();

		sort_ctx_s ctx;
		ctx.callback = callback;
		ctx.user = user;
#ifdef _MSC_VER
		qsort_s(m_pData, m_iCount, sizeof(T), sort_function_s, &ctx);
#else
		qsort_r(m_pData, m_iCount, sizeof(T), sort_function_s, &ctx);
#endif
		m_bBatchDirty = true;

		EndUpdate();
	}

	void Sort(int (*callback)(T a, T b))
	{
		Sort([](T a, T b, void* user) {
			auto cb = (int (*)(T, T))user;
			return cb(a, b);
		}, (void*)callback);
	}

	// Sort using the default comparer
	template <typename TCompare = SDefaultCompare>
	void Sort()
	{
		Sort([](T a, T b) {
			return TCompare::Compare(a, b);
		});
	}

	// Starts (or, if already inside one, extends) a batch of mutating calls
	// whose combined effect becomes visible to the reader atomically - only
	// the outermost StartUpdate()/EndUpdate() pair actually defers/publishes,
	// so it's safe to wrap already-batched code in another layer of these.
	//
	// m_pending is only peeked (not consumed) here, and only on the
	// outermost call - individual mutating calls made while a batch is open
	// accumulate into m_pBatchInserted/m_pBatchDeleted instead of touching
	// m_pending at all, so the reader sees either the pre-batch state or the
	// fully-published post-batch state, never something in between.
	void StartUpdate()
	{
		assert(m_iUpdateDepth >= 0);
		if (m_iUpdateDepth == 0)
		{
			// Reclaim anything retired before the batch started. Once the
			// batch is open, mutating calls must NOT reclaim - m_pBatchBaseline
			// (below) may itself get retired by a concurrent GetSnapshot()
			// mid-batch, and it has to survive un-freed until EndUpdate()
			// resolves it (see StorePendingSnapshot's CAS-failure path).
			ReclaimRetired();
			m_pBatchBaseline = m_pending.Get();
			m_iBatchInsertedCount = 0;
			m_iBatchDeletedCount = 0;
			m_bBatchDirty = false;
		}
		m_iUpdateDepth++;
	}

	// Ends (or, if nested, un-nests) a batch started with StartUpdate(). On
	// the outermost call, if anything actually changed, publishes a single
	// snapshot covering the whole batch - same publish/CAS-retry logic as a
	// single mutating call, just fed the batch's accumulated item lists
	// instead of one item.
	void EndUpdate()
	{
		assert(m_iUpdateDepth > 0);
		if (--m_iUpdateDepth > 0)
			return;

		if (m_bBatchDirty)
		{
			CowListWopsSnapshot<T>* newSnapshot = BuildSnapshot(m_pBatchBaseline,
				m_pBatchInserted, m_iBatchInsertedCount,
				m_pBatchDeleted, m_iBatchDeletedCount);
			StorePendingSnapshot(newSnapshot, m_pBatchBaseline,
				m_pBatchInserted, m_iBatchInsertedCount,
				m_pBatchDeleted, m_iBatchDeletedCount);
		}
		m_pBatchBaseline = nullptr;
	}

	CowListWopsSnapshot<T>& GetSnapshot()
	{
		CowListWopsSnapshot<T>* pending = m_pending.Set(nullptr);
		if (pending)
		{
			// Clean up items both added and removed.
			if (pending->GetInsertedCount() > 0 && pending->GetDeletedCount() > 0)
			{
				for (int i = pending->GetDeletedCount() - 1; i >= 0; i--)
				{
					if (pending->TrimFromInserted(pending->GetDeletedItem(i)))
					{
						pending->TrimFromDeleted(i);
					}
				}
			}

			// Retire the current one and replace with the pending one. Must not
			// delete m_current here - this runs on the audio thread. Hand it
			// off for the writer thread to free instead (see ReclaimRetired).
			//
			// Pushed onto the m_retired stack rather than stored in a single
			// slot: this retire step isn't atomic with consuming `pending`
			// above (the reconciliation loop runs in between), so by the time
			// we get here an arbitrary number of writer calls may already
			// have published and been retired again since we last checked -
			// m_retired may already be non-empty, and that's fine.
			CowListWopsSnapshot<T>* oldCurrent = m_current;
			CowListWopsSnapshot<T>* head = m_retired.Get();
			for (;;)
			{
				oldCurrent->next = head;
				CowListWopsSnapshot<T>* prevHead = m_retired.CompareExchange(oldCurrent, head);
				if (prevHead == head)
					break;
				head = prevHead;
			}
			m_current = pending;
		}
		else
		{
			m_current->ClearModifications();
		}

		return *m_current;
	}


	int Find(const T& arg)
	{
		for (int i = 0; i < GetCount(); i++)
		{
			if (GetAt(i) == arg)
				return i;
		}
		return -1;
	}

	void Remove(const T& arg)
	{
		int pos = Find(arg);
		if (pos >= 0)
			RemoveAt(pos);
	}

	int GetCount() const
	{
		return m_iCount;
	}

	T& operator[] (int index) const
	{
		return GetAt(index);
	}

	T& GetAt(int index) const
	{
		assert(index >= 0 && index < m_iCount);

		return m_pData[index];
	}

	int IndexOf(const T& item)
	{
		for (int i = 0; i < m_iCount; i++)
		{
			if (m_pData[i] == item)
				return i;
		}
		return -1;
	}



private:
	// Builds a new snapshot of the current m_pData, carrying forward
	// `pending`'s inserted/deleted lists (if any - pass nullptr for none)
	// plus `insertedItems`/`deletedItems` (this call's own contribution, or
	// an entire batch's worth accumulated by StartUpdate()/EndUpdate() -
	// either way, just items to append after whatever `pending` carries).
	CowListWopsSnapshot<T>* BuildSnapshot(CowListWopsSnapshot<T>* pending,
		const T* insertedItems, int insertedItemsCount,
		const T* deletedItems, int deletedItemsCount)
	{
		int pendingInsertedCount = pending ? pending->GetInsertedCount() : 0;
		int pendingDeletedCount = pending ? pending->GetDeletedCount() : 0;
		int insertedCount = pendingInsertedCount + insertedItemsCount;
		int deletedCount = pendingDeletedCount + deletedItemsCount;

		CowListWopsSnapshot<T>* newSnapshot = new CowListWopsSnapshot<T>(m_iCount, insertedCount, deletedCount);
		memcpy(newSnapshot->GetItemBuffer(), m_pData, sizeof(T) * m_iCount);

		if (pending)
		{
			memcpy(newSnapshot->GetInsertedBuffer(), pending->GetInsertedBuffer(), sizeof(T) * pendingInsertedCount);
			memcpy(newSnapshot->GetDeletedBuffer(), pending->GetDeletedBuffer(), sizeof(T) * pendingDeletedCount);
		}

		if (insertedItemsCount)
			memcpy(newSnapshot->GetInsertedBuffer() + pendingInsertedCount, insertedItems, sizeof(T) * insertedItemsCount);
		if (deletedItemsCount)
			memcpy(newSnapshot->GetDeletedBuffer() + pendingDeletedCount, deletedItems, sizeof(T) * deletedItemsCount);

		return newSnapshot;
	}

	void StorePendingSnapshot(CowListWopsSnapshot<T>* newSnapshot, CowListWopsSnapshot<T>* oldSnapshot,
		const T* insertedItems, int insertedItemsCount,
		const T* deletedItems, int deletedItemsCount)
	{
		// Try to store it
		if (!m_pending.TrySet(newSnapshot, oldSnapshot))
		{
			// Under the single-writer/single-reader contract, the only way
			// this CAS can fail is the reader's GetSnapshot() concurrently
			// swapping pending out via Set(nullptr) - and pulling out a
			// non-null value (i.e. oldSnapshot) always makes GetSnapshot()
			// retire m_current. So a CAS failure here means a retirement
			// just happened that nobody has reclaimed yet, and that
			// `newSnapshot` (built by merging with oldSnapshot's now-stale
			// inserted/deleted lists) is wrong - the reader already folded
			// all of that into its new baseline.
			//
			// Reclaim the unclaimed retirement, then rebuild containing only
			// *this* call's own delta (as if pending were null) and publish
			// that instead. Nothing else can be racing m_pending at this
			// point (the reader won't touch it again until its next
			// GetSnapshot(), and there's only one writer), so a plain Set()
			// is safe here.
			ReclaimRetired();

			delete newSnapshot;
			newSnapshot = BuildSnapshot(nullptr, insertedItems, insertedItemsCount, deletedItems, deletedItemsCount);
			m_pending.Set(newSnapshot);
		}
		else
		{
			// The previous snap shot was never used, discard it
			delete oldSnapshot;
		}
	}

	// Grow `buffer` (capacity `capacity`) so it can hold at least `needed`
	// items. Used for the StartUpdate()/EndUpdate() batch scratch buffers.
	// Returns false, leaving `buffer` and `capacity` unchanged, if the
	// allocation fails.
	static bool EnsureBatchCapacity(T*& buffer, int& capacity, int needed)
	{
		if (needed <= capacity)
			return true;
		int newCapacity = capacity == 0 ? 16 : capacity * 2;
		if (newCapacity < needed)
			newCapacity = needed;
		T* newBuffer = (T*)realloc(buffer, sizeof(T) * newCapacity);
		if (!newBuffer)
			return false;
		buffer = newBuffer;
		capacity = newCapacity;
		return true;
	}

	// Callers make room with EnsureBatchCapacity() before changing the list,
	// so these never need to grow
	void AppendBatchInserted(const T& val)
	{
		assert(m_iBatchInsertedCount < m_iBatchInsertedCapacity);
		m_pBatchInserted[m_iBatchInsertedCount++] = val;
	}

	void AppendBatchDeleted(const T& val)
	{
		assert(m_iBatchDeletedCount < m_iBatchDeletedCapacity);
		m_pBatchDeleted[m_iBatchDeletedCount++] = val;
	}


	// Writer side mutable data
	T* m_pData;
	int m_iCapacity;
	int m_iCount;
	int m_iGrowCapacity;
	int m_iInitialCapacity;

	// Pending immutable vector will be picked up on next snapshot
	Atomic<CowListWopsSnapshot<T>*> m_pending;

	// Current snapshot of the vector used by reader side
	CowListWopsSnapshot<T>* m_current;

	// Snapshot retired by the reader (GetSnapshot), awaiting deletion by the
	// writer thread - see ReclaimRetired() and the freeing note up top.
	Atomic<CowListWopsSnapshot<T>*> m_retired;

	// StartUpdate()/EndUpdate() batching state - all writer-thread-only,
	// none of it is ever visible to the reader. m_pBatchBaseline is what
	// m_pending held when the outermost StartUpdate() was called (peeked,
	// not consumed - see StartUpdate()); m_pBatchInserted/m_pBatchDeleted
	// accumulate this batch's own contribution, grown geometrically like
	// m_pData and reused across batches rather than freed each time.
	int m_iUpdateDepth;
	CowListWopsSnapshot<T>* m_pBatchBaseline;
	bool m_bBatchDirty;
	T* m_pBatchInserted;
	int m_iBatchInsertedCount;
	int m_iBatchInsertedCapacity;
	T* m_pBatchDeleted;
	int m_iBatchDeletedCount;
	int m_iBatchDeletedCapacity;
};


}
