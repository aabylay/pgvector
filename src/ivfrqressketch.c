#include "postgres.h"

#include <float.h>
#include <math.h>

#include "halfvec.h"			/* for USE_TARGET_CLONES */
#include "ivfrqres.h"
#include "miscadmin.h"
#include "port/pg_bitutils.h"
#include "storage/bufmgr.h"
#include "utils/memutils.h"

#if defined(USE_TARGET_CLONES) && defined(__x86_64__) && !defined(__llvm__)
#if defined(USE_ARCH_TARGETS)
#define RABITQ_TARGET_CLONES __attribute__((target_clones("default", "arch=x86-64-v3", "arch=x86-64-v4")))
#else
#define RABITQ_TARGET_CLONES __attribute__((target_clones("default", "fma", "popcnt", "avx512f")))
#endif
#else
#define RABITQ_TARGET_CLONES
#endif

/* Inline hardware popcount when available */
#if PG_VERSION_NUM >= 190000
#define rabitq_popcount64(x) ((uint32) pg_popcount64(x))
#elif defined(HAVE__BUILTIN_POPCOUNT) && (defined(HAVE_LONG_INT_64) || SIZEOF_LONG == 8)
#define rabitq_popcount64(x) ((uint32) __builtin_popcountl(x))
#elif defined(HAVE__BUILTIN_POPCOUNT) && (defined(HAVE_LONG_LONG_INT_64) || SIZEOF_LONG_LONG == 8)
#define rabitq_popcount64(x) ((uint32) __builtin_popcountll(x))
#else
#define rabitq_popcount64(x) ((uint32) pg_popcount64(x))
#endif

static inline double
NextStandardNormal(void)
{
	double		u1 = 1.0 - pg_prng_double(&pg_global_prng_state);
	double		u2 = pg_prng_double(&pg_global_prng_state);

	if (u1 < 1.0e-300)
		u1 = 1.0e-300;

	return sqrt(-2.0 * log(u1)) * cos(2.0 * M_PI * u2);
}

RABITQ_TARGET_CLONES static double
DotDouble(int n, const double * restrict a, const double * restrict b)
{
	double		sum = 0.0;

	for (int i = 0; i < n; i++)
		sum += a[i] * b[i];

	return sum;
}

RABITQ_TARGET_CLONES static void
AxpyDouble(int n, double alpha, const double * restrict x, double * restrict y)
{
	for (int i = 0; i < n; i++)
		y[i] -= alpha * x[i];
}

/*
 * Generate a D x D random orthogonal matrix via Box-Muller + modified
 * Gram-Schmidt with one re-orthogonalization pass.
 */
float *
IvfrqresGenerateRotation(int dimensions)
{
	Size		nfloats = mul_size((Size) dimensions, (Size) dimensions);
	double	   *W;
	float	   *P;

	W = (double *) palloc_extended(mul_size(nfloats, sizeof(double)), MCXT_ALLOC_HUGE);

	for (int i = 0; i < dimensions; i++)
	{
		double	   *wi = W + (Size) i * dimensions;

		CHECK_FOR_INTERRUPTS();

		for (int attempt = 0; attempt < 8; attempt++)
		{
			double		norm2;
			double		invNorm;

			for (int k = 0; k < dimensions; k++)
				wi[k] = NextStandardNormal();

			/* Modified Gram-Schmidt with one re-orthogonalization pass */
			for (int pass = 0; pass < 2; pass++)
			{
				for (int j = 0; j < i; j++)
				{
					const double *wj = W + (Size) j * dimensions;
					double		dot = DotDouble(dimensions, wi, wj);

					AxpyDouble(dimensions, dot, wj, wi);
				}
			}

			norm2 = DotDouble(dimensions, wi, wi);
			if (norm2 > 1.0e-24)
			{
				invNorm = 1.0 / sqrt(norm2);
				for (int k = 0; k < dimensions; k++)
					wi[k] *= invNorm;
				break;
			}

			if (attempt == 7)
				elog(ERROR, "failed to orthonormalize rotation matrix row %d", i);
		}
	}

	P = (float *) palloc_extended(mul_size(nfloats, sizeof(float)), MCXT_ALLOC_HUGE);
	for (Size i = 0; i < nfloats; i++)
		P[i] = (float) W[i];

#ifdef USE_ASSERT_CHECKING
	/* Verify orthogonality: |P x| == |x| within 1e-4 relative error */
	{
		float	   *tx = palloc_array_checked(float, dimensions);
		float	   *ty = palloc_array_checked(float, dimensions);
		double		normx2 = 0.0;
		double		normy2 = 0.0;
		double		relErr;

		for (int k = 0; k < dimensions; k++)
		{
			tx[k] = (float) (NextStandardNormal());
			normx2 += (double) tx[k] * (double) tx[k];
		}

		IvfrqresRotateVector(dimensions, P, tx, ty);

		for (int k = 0; k < dimensions; k++)
			normy2 += (double) ty[k] * (double) ty[k];

		if (normx2 > 0.0)
		{
			relErr = fabs(sqrt(normy2) - sqrt(normx2)) / sqrt(normx2);
			Assert(relErr < 1.0e-4);
		}

		pfree(tx);
		pfree(ty);
	}
#endif

	pfree(W);
	return P;
}

/*
 * Compute out = P * in, where P is D x D row-major float4.
 * in and out must not alias.
 */
RABITQ_TARGET_CLONES void
IvfrqresRotateVector(int dimensions, const float * restrict P,
						 const float * restrict in, float * restrict out)
{
	int			i = 0;

	Assert(in != out);

	for (; i + 3 < dimensions; i += 4)
	{
		const float * restrict r0 = P + (Size) i * dimensions;
		const float * restrict r1 = r0 + dimensions;
		const float * restrict r2 = r1 + dimensions;
		const float * restrict r3 = r2 + dimensions;
		float		s0 = 0.0f;
		float		s1 = 0.0f;
		float		s2 = 0.0f;
		float		s3 = 0.0f;

		for (int j = 0; j < dimensions; j++)
		{
			float		xj = in[j];

			s0 += r0[j] * xj;
			s1 += r1[j] * xj;
			s2 += r2[j] * xj;
			s3 += r3[j] * xj;
		}

		out[i] = s0;
		out[i + 1] = s1;
		out[i + 2] = s2;
		out[i + 3] = s3;
	}

	for (; i < dimensions; i++)
	{
		const float * restrict ri = P + (Size) i * dimensions;
		float		s = 0.0f;

		for (int j = 0; j < dimensions; j++)
			s += ri[j] * in[j];

		out[i] = s;
	}
}

void
IvfrqresRotateCenters(int dimensions, const float *P, IvfrqresVectorArray centers, float *scratch)
{
	for (int i = 0; i < centers->length; i++)
	{
		Vector	   *c = (Vector *) IvfrqresVectorArrayGet(centers, i);

		IvfrqresRotateVector(dimensions, P, c->x, scratch);
		memcpy(c->x, scratch, mul_size(sizeof(float), dimensions));
	}
}

/*
 * Write row-major D x D float4 rotation matrix across contiguous pages.
 */
BlockNumber
IvfrqresWriteRotationPages(Relation index, int dimensions, const float *P, ForkNumber forkNum)
{
	Size		totalFloats = mul_size((Size) dimensions, (Size) dimensions);
	Size		maxItemBytes = IvfrqresMaxItemSize();
	Size		maxFloatsPerPage = maxItemBytes / sizeof(float);
	Size		offset = 0;
	Buffer		buf;
	Page		page;
	GenericXLogState *state;
	BlockNumber startPage;

	if (maxFloatsPerPage < 1)
		elog(ERROR, "rotation chunk does not fit on page");

	buf = IvfrqresNewBuffer(index, forkNum);
	IvfrqresInitRegisterPage(index, &buf, &page, &state);
	startPage = BufferGetBlockNumber(buf);

	while (offset < totalFloats)
	{
		Size		remaining = totalFloats - offset;
		Size		chunk = Min(remaining, maxFloatsPerPage);
		Size		bytes = chunk * sizeof(float);

		if (PageGetFreeSpace(page) < bytes)
			IvfrqresAppendPage(index, &buf, &page, &state, forkNum);

		if (PageAddItem(page, (Item) (P + offset), bytes, InvalidOffsetNumber, false, false) == InvalidOffsetNumber)
			elog(ERROR, "failed to add rotation matrix item to \"%s\"", RelationGetRelationName(index));

		offset += chunk;
	}

	IvfrqresCommitBuffer(buf, state);
	return startPage;
}

/*
 * Encode RaBitQ sketch payload (16 + 8 * sketchWords bytes):
 * float4 fAdd, float4 fRescale, float4 errHead, float4 errTail (= 0), uint64 bits[sketchWords].
 */
void
IvfrqresEncodeSketch(int dimensions, int sketchWords, bool isL2,
						 const float *vRot, const float *cRot, char *payloadOut)
{
	double		norm2 = 0.0;
	double		absSum = 0.0;
	double		cDotR = 0.0;
	double		x0;
	double		mu = isL2 ? 2.0 : 1.0;
	float4		fAdd;
	float4		fRescale;
	float4		errHead;
	float4		errTail = 0.0f;
	uint64	   *bits = (uint64 *) (payloadOut + 16);

	memset(bits, 0, (Size) sketchWords * sizeof(uint64));

	for (int i = 0; i < dimensions; i++)
	{
		double		ri = (double) vRot[i] - (double) cRot[i];

		norm2 += ri * ri;
		absSum += fabs(ri);
		cDotR += (double) cRot[i] * ri;

		if (ri >= 0.0)
			bits[i >> 6] |= ((uint64) 1) << (i & 63);
	}

	if (norm2 <= 0.0 || absSum <= 0.0)
	{
		x0 = 0.0;
		errHead = 0.0f;
	}
	else if (dimensions <= 1)
	{
		x0 = norm2 / absSum;
		errHead = 0.0f;
	}
	else
	{
		double		norm = sqrt(norm2);
		double		a = absSum / (sqrt((double) dimensions) * norm);
		double		ratio;

		x0 = norm2 / absSum;

		if (a >= 1.0)
			ratio = 0.0;
		else
			ratio = sqrt((1.0 - a * a) / (a * a));

		errHead = (float4) (mu * norm * ratio / sqrt((double) (dimensions - 1)));
	}

	if (isL2)
	{
		fAdd = (float4) norm2;
		fRescale = (float4) (-2.0 * x0);
	}
	else
	{
		fAdd = (float4) (-cDotR);
		fRescale = (float4) (-x0);
	}

	memcpy(payloadOut + 0, &fAdd, sizeof(float4));
	memcpy(payloadOut + 4, &fRescale, sizeof(float4));
	memcpy(payloadOut + 8, &errHead, sizeof(float4));
	memcpy(payloadOut + 12, &errTail, sizeof(float4));
}

/*
 * Prepare 4-bit quantized query planes and constants for one list.
 */
RABITQ_TARGET_CLONES void
IvfrqresPrepareListQuery(int dimensions, int sketchWords, bool isL2, double epsilon,
							 const float *qRot, const float *cRot,
							 float *qCenterScratch, uint64 *planesScratch,
							 IvfrqresListQuery *qprep)
{
	double		qNorm2 = 0.0;
	double		qDotC = 0.0;
	double		lo = DBL_MAX;
	double		hi = -DBL_MAX;
	double		delta;
	double		sumQ = 0.0;
	uint64	   *p0 = planesScratch;
	uint64	   *p1 = p0 + sketchWords;
	uint64	   *p2 = p1 + sketchWords;
	uint64	   *p3 = p2 + sketchWords;

	for (int i = 0; i < dimensions; i++)
	{
		double		qci = (double) qRot[i] - (double) cRot[i];

		qCenterScratch[i] = (float) qci;
		qNorm2 += qci * qci;
		qDotC += (double) qRot[i] * (double) cRot[i];

		if (qci < lo)
			lo = qci;
		if (qci > hi)
			hi = qci;
	}

	memset(planesScratch, 0, mul_size(4, mul_size((Size) sketchWords, sizeof(uint64))));

	if (hi > lo)
	{
		double		invDelta;

		delta = (hi - lo) / 15.0;
		invDelta = 1.0 / delta;

		for (int i = 0; i < dimensions; i++)
		{
			int			u = (int) lround(((double) qCenterScratch[i] - lo) * invDelta);
			int			w = i >> 6;
			uint64		mask = ((uint64) 1) << (i & 63);

			if (u < 0)
				u = 0;
			else if (u > 15)
				u = 15;

			sumQ += lo + delta * (double) u;

			if (u & 1)
				p0[w] |= mask;
			if (u & 2)
				p1[w] |= mask;
			if (u & 4)
				p2[w] |= mask;
			if (u & 8)
				p3[w] |= mask;
		}
	}
	else
	{
		delta = 0.0;
		sumQ = (double) dimensions * lo;
	}

	qprep->gAdd = isL2 ? qNorm2 : (-qDotC);
	qprep->gErrHead = epsilon * sqrt(qNorm2 + delta * delta * (double) dimensions / (12.0 * 0.3634));
	qprep->lo = lo;
	qprep->delta = delta;
	qprep->sumQ = sumQ;
	qprep->sketchWords = sketchWords;
	qprep->planes = planesScratch;
}

static pg_attribute_always_inline float4
EvalOneSketchItem(const IvfrqresSketchItem *item, const IvfrqresListQuery *qp)
{
	int			words = qp->sketchWords;
	const uint64 *p0 = qp->planes;
	const uint64 *p1 = p0 + words;
	const uint64 *p2 = p1 + words;
	const uint64 *p3 = p2 + words;
	uint32		pc = 0;
	uint32		c0 = 0;
	uint32		c1 = 0;
	uint32		c2 = 0;
	uint32		c3 = 0;
	uint32		A;
	double		S;
	double		est;
	const char *bitsp = (const char *) item + offsetof(IvfrqresSketchItem, bits);

	Assert(item->errTail == 0.0f);

	for (int w = 0; w < words; w++)
	{
		uint64		bw;

		memcpy(&bw, bitsp + (Size) w * sizeof(uint64), sizeof(uint64));
		pc += rabitq_popcount64(bw);
		c0 += rabitq_popcount64(bw & p0[w]);
		c1 += rabitq_popcount64(bw & p1[w]);
		c2 += rabitq_popcount64(bw & p2[w]);
		c3 += rabitq_popcount64(bw & p3[w]);
	}

	A = c0 + (c1 << 1) + (c2 << 2) + (c3 << 3);
	S = 2.0 * (qp->lo * (double) pc + qp->delta * (double) A) - qp->sumQ;
	est = (double) item->fAdd + qp->gAdd + (double) item->fRescale * S;

	return (float4) (est - (double) item->errHead * qp->gErrHead);
}

RABITQ_TARGET_CLONES bool
IvfrqresScanSketchPage(Page page, uint32 hwm,
						   const unsigned char *passBits, uint32 passHwm,
						   const IvfrqresListQuery *qp,
						   IvfrqresCandHeap *candHeap, int maxCands,
						   int64 *sketchCandidates)
{
	OffsetNumber maxoffno = PageGetMaxOffsetNumber(page);

	for (OffsetNumber offno = FirstOffsetNumber; offno <= maxoffno; offno = OffsetNumberNext(offno))
	{
		const IvfrqresSketchItem *item =
			(const IvfrqresSketchItem *) PageGetItem(page, PageGetItemId(page, offno));
		uint32		eid = item->entry_id;
		IvfrqresCandNode node;

		if (eid >= hwm)
			continue;
		if (passBits != NULL)
		{
			if (eid >= passHwm || (passBits[eid >> 3] & (1u << (eid & 7))) == 0)
				continue;
		}

		node.lb = EvalOneSketchItem(item, qp);
		node.vecBlkno = item->vecBlkno;
		node.entry_id = eid;
		node.vecOffno = InvalidOffsetNumber;
		ItemPointerSetInvalid(&node.tid);

		(*sketchCandidates)++;

		if (!IvfrqresCandHeapAppend(candHeap, node, maxCands))
			return false;
	}

	return true;
}

RABITQ_TARGET_CLONES bool
IvfrqresEvalSketchBatch(const IvfrqresSketchItem **items, int nitems,
							const IvfrqresListQuery *qp,
							IvfrqresCandHeap *candHeap, int maxCands,
							int64 *sketchCandidates)
{
	for (int i = 0; i < nitems; i++)
	{
		const IvfrqresSketchItem *item = items[i];
		IvfrqresCandNode node;

		node.lb = EvalOneSketchItem(item, qp);
		node.vecBlkno = item->vecBlkno;
		node.entry_id = item->entry_id;
		node.vecOffno = InvalidOffsetNumber;
		ItemPointerSetInvalid(&node.tid);

		(*sketchCandidates)++;

		if (!IvfrqresCandHeapAppend(candHeap, node, maxCands))
			return false;
	}

	return true;
}

RABITQ_TARGET_CLONES float4
IvfrqresEvalOneSketch(const IvfrqresSketchItem *item,
					  const IvfrqresListQuery *qp)
{
	return EvalOneSketchItem(item, qp);
}
