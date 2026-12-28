/*
 *  The contents of this file are subject to the Initial
 *  Developer's Public License Version 1.0 (the "License");
 *  you may not use this file except in compliance with the
 *  License. You may obtain a copy of the License at
 *  http://www.ibphoenix.com/main.nfs?a=ibphoenix&page=ibp_idpl.
 *
 *  Software distributed under the License is distributed AS IS,
 *  WITHOUT WARRANTY OF ANY KIND, either express or implied.
 *  See the License for the specific language governing rights
 *  and limitations under the License.
 *
 *  The Original Code was created by the Firebird Open Source RDBMS project.
 *
 *  All Rights Reserved.
 *  Contributor(s): ______________________________________.
 */

#include "firebird.h"
#include "boost/test/unit_test.hpp"
#include "../dsql/AggNodes.h"
#include "../dsql/DsqlCompilerScratch.h"
#include "../dsql/ExprNodes.h"
#include "../jrd/RecordSourceNodes.h"
#include "../jrd/jrd.h"
#include "../jrd/met.h"

#include <cstring>
#include <string>

using namespace Firebird;
using namespace Jrd;

namespace
{

struct GroupingTestEnv
{
	ThreadContextHolder tdbb;
	MemoryPool& pool;
	Jrd::ContextPoolHolder contextPool;
	Database* dbb;
	DsqlCompilerScratch* scratch;

	GroupingTestEnv()
		: pool(*getDefaultMemoryPool()),
		  contextPool(tdbb, &pool),
		  dbb(Database::create(nullptr, false)),
		  scratch(FB_NEW_POOL(pool) DsqlCompilerScratch(pool, nullptr, nullptr))
	{
		tdbb->setDatabase(dbb);
	}

	~GroupingTestEnv()
	{
		dbb->dbb_mdc->cleanup(tdbb);
		Database::destroy(dbb);
	}
};

SINT64 getLiteralInt64(const LiteralNode* node)
{
	BOOST_REQUIRE(node != nullptr);
	BOOST_REQUIRE_EQUAL(node->litDesc.dsc_dtype, dtype_int64);
	return *reinterpret_cast<const SINT64*>(node->litDesc.dsc_address);
}

FieldNode* makeRawField(MemoryPool& pool, const char* name, const char* qualifier = nullptr)
{
	auto* field = FB_NEW_POOL(pool) FieldNode(pool);
	field->dsqlName = MetaName(name);
	if (qualifier)
		field->dsqlQualifier = QualifiedName(qualifier);
	return field;
}

FieldNode* makeResolvedIntField(MemoryPool& pool, dsql_ctx* ctx, const char* name)
{
	auto* fld = FB_NEW_POOL(pool) dsql_fld(pool);
	fld->fld_name = MetaName(name);
	fld->dtype = dtype_long;
	fld->length = sizeof(SLONG);

	auto* field = FB_NEW_POOL(pool) FieldNode(pool, ctx, fld, nullptr);
	dsc intDesc;
	intDesc.makeLong(0);
	field->setDsqlDesc(intDesc);
	return field;
}

bool checkStatusHasMessage(const status_exception& ex, ISC_STATUS expectedCode, const char* substr)
{
	const ISC_STATUS* status = ex.value();
	bool hasCode = false;
	bool hasText = (substr == nullptr);

	for (const ISC_STATUS* p = status; *p != isc_arg_end; )
	{
		const ISC_STATUS tag = *p++;
		if (tag == isc_arg_gds)
		{
			if (*p == expectedCode)
				hasCode = true;
			++p;
		}
		else if (tag == isc_arg_string || tag == isc_arg_interpreted)
		{
			const char* text = reinterpret_cast<const char*>(*p++);
			if (substr && text && std::strstr(text, substr))
				hasText = true;
		}
		else if (tag == isc_arg_cstring)
		{
			const size_t len = static_cast<size_t>(*p++);
			const char* text = reinterpret_cast<const char*>(*p++);
			if (substr && text && std::string(text, len).find(substr) != std::string::npos)
				hasText = true;
		}
		else
		{
			++p;
		}
	}

	return hasCode && hasText;
}

} // namespace

BOOST_AUTO_TEST_SUITE(EngineSuite)
BOOST_AUTO_TEST_SUITE(GroupingSetsSuite)

BOOST_AUTO_TEST_CASE(GroupingClauseAppendAndAdvancedDetection)
{
	GroupingTestEnv env;
	auto& pool = env.pool;

	auto* simpleA = FB_NEW_POOL(pool) GroupingClause(pool);
	simpleA->legacyGroup = FB_NEW_POOL(pool) ValueListNode(pool, makeRawField(pool, "A"));
	simpleA->addElement(GroupingClause::Element::Type::SIMPLE, simpleA->legacyGroup);
	BOOST_CHECK(!simpleA->hasAdvancedGrouping());

	auto* simpleB = FB_NEW_POOL(pool) GroupingClause(pool);
	simpleB->legacyGroup = FB_NEW_POOL(pool) ValueListNode(pool, makeRawField(pool, "B"));
	simpleB->addElement(GroupingClause::Element::Type::SIMPLE, simpleB->legacyGroup);
	simpleA->append(simpleB);
	BOOST_CHECK(!simpleA->hasAdvancedGrouping());
	BOOST_REQUIRE(simpleA->legacyGroup != nullptr);
	BOOST_CHECK_EQUAL(simpleA->legacyGroup->items.getCount(), 2u);

	auto* emptySet = FB_NEW_POOL(pool) GroupingClause(pool);
	emptySet->legacyGroup = FB_NEW_POOL(pool) ValueListNode(pool, 0u);
	emptySet->addElement(GroupingClause::Element::Type::EMPTY, emptySet->legacyGroup);
	BOOST_CHECK(!emptySet->hasAdvancedGrouping());

	// Appending an empty set to a simple list produces advanced grouping
	simpleA->append(emptySet);
	BOOST_CHECK(simpleA->hasAdvancedGrouping());
	BOOST_CHECK(simpleA->legacyGroup == nullptr);

	// ROLLUP / CUBE / GROUPING_SETS always report advanced grouping
	auto* rollupC = FB_NEW_POOL(pool) GroupingClause(pool);
	rollupC->addElement(GroupingClause::Element::Type::ROLLUP, nullptr, simpleB);
	BOOST_CHECK(rollupC->hasAdvancedGrouping());
	BOOST_CHECK(rollupC->legacyGroup == nullptr);
}

BOOST_AUTO_TEST_CASE(GroupingNodeTypesAndLowering)
{
	GroupingTestEnv env;
	auto& pool = env.pool;

	auto* ctx = FB_NEW_POOL(pool) dsql_ctx(pool);
	ctx->ctx_scope_level = 0;
	ctx->ctx_internal_alias = QualifiedName("T");

	FieldNode* fieldA = makeResolvedIntField(pool, ctx, "A");
	FieldNode* fieldB = makeResolvedIntField(pool, ctx, "B");

	// Single-arg GROUPING returns INTEGER (dtype_long)
	auto* singleArgs = FB_NEW_POOL(pool) ValueListNode(pool, fieldA);
	auto* singleGrouping = FB_NEW_POOL(pool) GroupingNode(pool, singleArgs, false);
	BOOST_CHECK(!singleGrouping->returnsInt64());
	BOOST_CHECK_EQUAL(singleGrouping->getDsqlDesc().dsc_dtype, dtype_long);
	BOOST_CHECK_EQUAL(std::string(singleGrouping->getDsqlFunctionName()), "GROUPING");

	// Multi-arg GROUPING and GROUPING_ID return BIGINT (dtype_int64)
	auto* multiArgs = FB_NEW_POOL(pool) ValueListNode(pool, fieldA);
	multiArgs->add(fieldB);
	auto* multiGrouping = FB_NEW_POOL(pool) GroupingNode(pool, multiArgs, false);
	auto* multiGroupingId = FB_NEW_POOL(pool) GroupingNode(pool, multiArgs, true);
	BOOST_CHECK(multiGrouping->returnsInt64());
	BOOST_CHECK_EQUAL(multiGrouping->getDsqlDesc().dsc_dtype, dtype_int64);
	BOOST_CHECK(multiGroupingId->returnsInt64());
	BOOST_CHECK_EQUAL(multiGroupingId->getDsqlDesc().dsc_dtype, dtype_int64);
	BOOST_CHECK_EQUAL(std::string(multiGroupingId->getDsqlFunctionName()), "GROUPING_ID");

	// dsqlMatch / sameAs consistency
	BOOST_CHECK(multiGrouping->dsqlMatch(env.scratch, multiGroupingId, true));
	BOOST_CHECK(!singleGrouping->dsqlMatch(env.scratch, multiGrouping, true));

	// Build GroupingSpec with dimensions [A, B]
	auto* spec = FB_NEW_POOL(pool) GroupingSpec(pool);
	auto& dimA = spec->dimensions.add();
	dimA.index = 0;
	dimA.expr = fieldA;
	auto& dimB = spec->dimensions.add();
	dimB.index = 1;
	dimB.expr = fieldB;

	env.scratch->activeGroupingSpec = spec;
	env.scratch->activeGroupingScopeLevel = 0;

	// Set (A, B) -> GROUPING(A)=0, GROUPING_ID(A, B)=0
	SortedArray<unsigned> setAB(pool);
	setAB.add(0);
	setAB.add(1);
	env.scratch->activeGroupingSet = &setAB;

	{
		auto* loweredSingle = nodeAs<LiteralNode>(singleGrouping->dsqlPass(env.scratch));
		BOOST_REQUIRE(loweredSingle != nullptr);
		BOOST_CHECK_EQUAL(loweredSingle->getSlong(), 0);

		auto* loweredMulti = nodeAs<LiteralNode>(multiGroupingId->dsqlPass(env.scratch));
		BOOST_CHECK_EQUAL(getLiteralInt64(loweredMulti), 0);
	}

	// Set (A) -> GROUPING(A)=0, GROUPING_ID(A, B)=1
	SortedArray<unsigned> setA(pool);
	setA.add(0);
	env.scratch->activeGroupingSet = &setA;

	{
		auto* loweredSingle = nodeAs<LiteralNode>(singleGrouping->dsqlPass(env.scratch));
		BOOST_REQUIRE(loweredSingle != nullptr);
		BOOST_CHECK_EQUAL(loweredSingle->getSlong(), 0);

		auto* loweredMulti = nodeAs<LiteralNode>(multiGroupingId->dsqlPass(env.scratch));
		BOOST_CHECK_EQUAL(getLiteralInt64(loweredMulti), 1);
	}

	// Empty set () -> GROUPING(A)=1, GROUPING_ID(A, B)=3
	SortedArray<unsigned> setEmpty(pool);
	env.scratch->activeGroupingSet = &setEmpty;

	{
		auto* loweredSingle = nodeAs<LiteralNode>(singleGrouping->dsqlPass(env.scratch));
		BOOST_REQUIRE(loweredSingle != nullptr);
		BOOST_CHECK_EQUAL(loweredSingle->getSlong(), 1);

		auto* loweredMulti = nodeAs<LiteralNode>(multiGroupingId->dsqlPass(env.scratch));
		BOOST_CHECK_EQUAL(getLiteralInt64(loweredMulti), 3);
	}

	// Speculative matching must not invoke dsqlPass on aggregates or parameters
	auto* sumNode = FB_NEW_POOL(pool) SumAggNode(pool, false, fieldA);
	BOOST_CHECK(env.scratch->makeGroupingValue(sumNode) == nullptr);

	auto* paramNode = FB_NEW_POOL(pool) ParameterNode(pool);
	BOOST_CHECK(env.scratch->makeGroupingValue(paramNode) == nullptr);
}

BOOST_AUTO_TEST_CASE(GroupingNodeInvalidContextsRaiseSqlError)
{
	GroupingTestEnv env;
	auto& pool = env.pool;

	FieldNode* fieldA = makeRawField(pool, "A");
	auto* args = FB_NEW_POOL(pool) ValueListNode(pool, fieldA);
	auto* groupingNode = FB_NEW_POOL(pool) GroupingNode(pool, args, false);
	auto* groupingIdNode = FB_NEW_POOL(pool) GroupingNode(pool, args, true);

	// No active grouping context (e.g. UPDATE / INSERT / JOIN ON / plain GROUP BY)
	// must raise -104 / isc_dsql_command_err with the right function name, not isc_wish_list.
	try
	{
		groupingNode->dsqlPass(env.scratch);
		BOOST_FAIL("Expected status_exception for GROUPING without extended grouping context");
	}
	catch (const status_exception& ex)
	{
		BOOST_CHECK(checkStatusHasMessage(ex, isc_dsql_command_err,
			"GROUPING is only allowed with ROLLUP, CUBE or GROUPING SETS"));
	}

	try
	{
		groupingIdNode->dsqlPass(env.scratch);
		BOOST_FAIL("Expected status_exception for GROUPING_ID without extended grouping context");
	}
	catch (const status_exception& ex)
	{
		BOOST_CHECK(checkStatusHasMessage(ex, isc_dsql_command_err,
			"GROUPING_ID is only allowed with ROLLUP, CUBE or GROUPING SETS"));
	}

	// WHERE clause rejection
	{
		AutoSetRestore<USHORT> autoWhere(&env.scratch->inWhereClause, 1);
		try
		{
			groupingNode->dsqlPass(env.scratch);
			BOOST_FAIL("Expected status_exception for GROUPING in WHERE");
		}
		catch (const status_exception& ex)
		{
			BOOST_CHECK(checkStatusHasMessage(ex, isc_dsql_command_err,
				"GROUPING is not allowed in the WHERE clause"));
		}
	}

	// GROUP BY clause rejection
	{
		AutoSetRestore<USHORT> autoGroup(&env.scratch->inGroupByClause, 1);
		try
		{
			groupingIdNode->dsqlPass(env.scratch);
			BOOST_FAIL("Expected status_exception for GROUPING_ID in GROUP BY");
		}
		catch (const status_exception& ex)
		{
			BOOST_CHECK(checkStatusHasMessage(ex, isc_dsql_command_err,
				"GROUPING_ID is not allowed in the GROUP BY clause"));
		}
	}

	// Aggregate argument rejection
	{
		AutoSetRestore<USHORT> autoAgg(&env.scratch->inAggregateFunction, 1);
		try
		{
			groupingNode->dsqlPass(env.scratch);
			BOOST_FAIL("Expected status_exception for GROUPING inside aggregate");
		}
		catch (const status_exception& ex)
		{
			BOOST_CHECK(checkStatusHasMessage(ex, isc_dsql_command_err,
				"GROUPING is not allowed in aggregate function arguments"));
		}
	}
}

BOOST_AUTO_TEST_CASE(CorrelatedOuterFieldSubstitution)
{
	GroupingTestEnv env;
	auto& pool = env.pool;

	auto* outerCtx = FB_NEW_POOL(pool) dsql_ctx(pool);
	outerCtx->ctx_scope_level = 0;
	outerCtx->ctx_internal_alias = QualifiedName("T");

	auto* innerCtx = FB_NEW_POOL(pool) dsql_ctx(pool);
	innerCtx->ctx_scope_level = 1;
	innerCtx->ctx_internal_alias = QualifiedName("T2");

	FieldNode* resolvedOuterA = makeResolvedIntField(pool, outerCtx, "A");
	FieldNode* resolvedInnerA = makeResolvedIntField(pool, innerCtx, "A");

	auto* spec = FB_NEW_POOL(pool) GroupingSpec(pool);
	auto& dimA = spec->dimensions.add();
	dimA.index = 0;
	dimA.expr = makeRawField(pool, "A");

	SortedArray<unsigned> emptySet(pool);
	env.scratch->activeGroupingSpec = spec;
	env.scratch->activeGroupingSet = &emptySet;
	env.scratch->activeGroupingScopeLevel = 0;
	env.scratch->scopeLevel = 1;
	env.scratch->inWhereClause = 1;

	// Outer correlated reference in a rolled-up set must be replaced by typed NULL (CastNode).
	ValueExprNode* outerReplacement = env.scratch->makeGroupingValue(resolvedOuterA);
	auto* castNull = nodeAs<CastNode>(outerReplacement);
	BOOST_REQUIRE(castNull != nullptr);
	BOOST_CHECK(nodeIs<NullNode>(castNull->source));
	BOOST_CHECK_EQUAL(castNull->castDesc.dsc_dtype, dtype_long);

	// Inner-scope field with the same name must NOT be replaced.
	BOOST_CHECK(env.scratch->makeGroupingValue(resolvedInnerA) == nullptr);

	// Outer correlated reference when dimension A IS present in the set must NOT be replaced.
	SortedArray<unsigned> setA(pool);
	setA.add(0);
	env.scratch->activeGroupingSet = &setA;
	BOOST_CHECK(env.scratch->makeGroupingValue(resolvedOuterA) == nullptr);
}

BOOST_AUTO_TEST_SUITE_END()
BOOST_AUTO_TEST_SUITE_END()
