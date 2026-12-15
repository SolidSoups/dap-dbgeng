#include "util/call_expression.h"

#include <gtest/gtest.h>

using dap_dbgeng::util::call_expression;
using dap_dbgeng::util::call_step;
using dap_dbgeng::util::parse_call_expression;
using dap_dbgeng::util::pdb_spelling;
using dap_dbgeng::util::root_names;
using kind = call_expression::kind;

TEST(CallExpression, PlainExpressionsStayPlain)
{
    for (const char *text :
         {"Health", "this->Health", "Items[3].Name", "a + (b)", "(int)(x)", "(a) > (b)", "sizeof(x)", "sizeof (Foo)",
          "static_cast<int>(x)", "reinterpret_cast<Foo*>(p)->X", "int(x)", "\"Foo()\"", "'('", "a < b", "a > (b)",
          "$TID", "@$curprocess.Threads.Count()", "", "  ", "Mod!Global.X", "1.5e3", "x == 0x1f", "ptr->*(q)", "*p"})
    {
        EXPECT_EQ(parse_call_expression(text).shape, kind::plain) << text;
    }
}

TEST(CallExpression, TheFourForms)
{
    auto e = parse_call_expression("Request.Target.IsValid()");
    ASSERT_EQ(e.shape, kind::call);
    EXPECT_EQ(e.object, "Request.Target");
    ASSERT_EQ(e.steps.size(), 1u);
    EXPECT_EQ(e.steps[0].name, "IsValid");
    EXPECT_EQ(e.steps[0].by, call_step::link::dot);
    EXPECT_TRUE(e.steps[0].arguments.empty());

    e = parse_call_expression("Ptrs[i + 1]->Scale( 2 , \"a,b)\" , x[1] )");
    ASSERT_EQ(e.shape, kind::call);
    EXPECT_EQ(e.object, "Ptrs[i + 1]");
    EXPECT_EQ(e.steps[0].by, call_step::link::arrow);
    EXPECT_EQ(e.steps[0].arguments, (std::vector<std::string>{"2", "\"a,b)\"", "x[1]"}));

    e = parse_call_expression("ns::Twice(4)");
    ASSERT_EQ(e.shape, kind::call);
    EXPECT_EQ(e.object, "");
    EXPECT_EQ(e.steps[0].name, "ns::Twice");

    e = parse_call_expression("TBox<int, TIn<32>>::Max()");
    ASSERT_EQ(e.shape, kind::call);
    EXPECT_EQ(e.steps[0].name, "TBox<int,TIn<32> >::Max");
}

TEST(CallExpression, ChainsNegationAndComparison)
{
    auto e = parse_call_expression("!Owner()->Box.Get(1).Name");
    ASSERT_EQ(e.shape, kind::call);
    EXPECT_TRUE(e.negate);
    ASSERT_EQ(e.steps.size(), 4u);
    EXPECT_TRUE(e.steps[0].is_call);
    EXPECT_FALSE(e.steps[1].is_call);
    EXPECT_TRUE(e.steps[2].is_call);
    EXPECT_FALSE(e.steps[3].is_call);

    e = parse_call_expression("A.Num() >= Other->Limit");
    ASSERT_EQ(e.shape, kind::call);
    EXPECT_EQ(e.comparison, ">=");
    EXPECT_EQ(e.operand, "Other->Limit");

    e = parse_call_expression("(*Ptr).Num() == -3");
    ASSERT_EQ(e.shape, kind::call);
    EXPECT_EQ(e.object, "(*Ptr)");
    EXPECT_EQ(e.operand, "-3");

    e = parse_call_expression("((Foo*)Ptr)->Num() < 3");
    ASSERT_EQ(e.shape, kind::call);
    EXPECT_EQ(e.object, "((Foo*)Ptr)");
}

TEST(CallExpression, RefusedShapesSayWhy)
{
    for (const char *text :
         {"Foo(Bar())", "a.F() && b.G()", "a.F() || x", "a.F() + 1", "1 < a.F()", "a.F() == b.G()", "a.F() == 1 && x",
          "a()()", "a.b().c().d().e().f()", "a[F()].G()", "(Foo*)p->F()", "-a.F()", "*a.F()", "a.F(", "a.F(1,)",
          "a.F()[2]", "x ? a.F() : 0", "!a.F() == 1", "a.F() == 1 == 1", "x + a.F()"})
    {
        const auto e = parse_call_expression(text);
        EXPECT_EQ(e.shape, kind::unsupported) << text;
        EXPECT_FALSE(e.reason.empty()) << text;
    }
}

TEST(CallExpression, NamesToLookUp)
{
    EXPECT_EQ(root_names("this->A.B + C * 0x1f - ns::D"), (std::vector<std::string>{"this", "C", "ns::D"}));
    EXPECT_EQ(root_names("Mod!Glob.X[i]"), (std::vector<std::string>{"Mod!Glob", "i"}));
    EXPECT_EQ(root_names("\"text\" == 1.5f"), (std::vector<std::string>{}));
    EXPECT_EQ(root_names("$TID"), (std::vector<std::string>{"$TID"}));
    EXPECT_EQ(root_names("a != b"), (std::vector<std::string>{"a", "b"}));
}

TEST(CallExpression, SpellsOutThis)
{
    const auto is_member = [](const std::string &name) { return name == "A"; };
    using dap_dbgeng::util::spell_out_this;
    EXPECT_EQ(spell_out_this("A.A[A + B] + x->A + AA + \"A\"", is_member), "this->A.A[this->A + B] + x->A + AA + \"A\"");
    EXPECT_EQ(spell_out_this("(*A).x", is_member), "(*this->A).x");
}

TEST(CallExpression, PdbSpelling)
{
    EXPECT_EQ(pdb_spelling("TArray< unsigned char , Foo<32>>"), "TArray<unsigned char,Foo<32> >");
    EXPECT_EQ(pdb_spelling("::IsValid"), "IsValid");
}
