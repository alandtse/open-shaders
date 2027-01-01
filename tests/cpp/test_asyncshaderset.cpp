#include "Utils/AsyncShaderSet.h"
#include "Utils/LazyShader.h"

#include <catch2/catch_test_macros.hpp>

#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace
{
	template <class T>
	struct Counted : T
	{
		virtual ~Counted() = default;
		HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void**) override { return E_NOINTERFACE; }
		ULONG STDMETHODCALLTYPE AddRef() override { return ++references; }
		ULONG STDMETHODCALLTYPE Release() override { return --references; }
		ULONG references = 1;
	};

	struct FakeShader : Counted<ID3D11ComputeShader>
	{
		void STDMETHODCALLTYPE GetDevice(ID3D11Device**) override {}
		HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT*, void*) override { return E_NOTIMPL; }
		HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void*) override { return E_NOTIMPL; }
		HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown*) override { return E_NOTIMPL; }
	};

	struct FakeBlob : Counted<ID3DBlob>
	{
		void* STDMETHODCALLTYPE GetBufferPointer() override { return nullptr; }
		SIZE_T STDMETHODCALLTYPE GetBufferSize() override { return 0; }
	};

	struct Submission
	{
		std::wstring path;
		std::string entry;
		int stage;
		std::function<void(ID3D11DeviceChild*, ID3DBlob*)> finish;
	};
	std::vector<Submission> submissions;
	std::uint64_t sourceEdits = 0;
	std::uint64_t cacheClears = 0;

	/** @brief One queued compute shader, driven the way a feature drives its set. */
	struct Owner
	{
		Owner() { submissions.clear(); }
		void Update()
		{
			shaders.Update([this](Util::AsyncShaderSet& a_set) {
				a_set.Add<ID3D11ComputeShader>(shader, L"Blur.hlsl", {}, "BlurMain", &bytecode);
			});
		}
		winrt::com_ptr<ID3D11ComputeShader> shader;
		winrt::com_ptr<ID3DBlob> bytecode;
		Util::AsyncShaderSet shaders;
	};
}

namespace Util
{
	void AsyncShaderSet::Submit(std::wstring a_path, std::string a_entry, Defines, Stage a_stage, Finish a_finish)
	{
		submissions.push_back({ std::move(a_path), std::move(a_entry), static_cast<int>(a_stage), std::move(a_finish) });
	}

	std::uint64_t AsyncShaderSet::FailureGeneration() { return sourceEdits; }
	std::uint64_t AsyncShaderSet::QueueGeneration() { return cacheClears; }
}

TEST_CASE("A queued shader reaches its owner at the next update", "[asyncshaderset]")
{
	FakeShader shader;
	FakeBlob blob;
	{
		Owner owner;
		owner.Update();
		REQUIRE(submissions.size() == 1);
		CHECK(submissions[0].path == L"Blur.hlsl");
		CHECK(submissions[0].entry == "BlurMain");
		CHECK(owner.shaders.Pending());

		submissions[0].finish(&shader, &blob);
		CHECK_FALSE(owner.shader);
		owner.Update();
		CHECK(owner.shader.get() == &shader);
		CHECK(owner.bytecode.get() == &blob);
		CHECK_FALSE(owner.shaders.Pending());

		owner.Update();
		CHECK(submissions.size() == 1);
	}
	CHECK(shader.references == 0);
	CHECK(blob.references == 1);
}

TEST_CASE("A failed shader is queued again only after a source edit", "[asyncshaderset]")
{
	Owner owner;
	owner.Update();
	submissions[0].finish(nullptr, nullptr);
	owner.Update();
	CHECK_FALSE(owner.shaders.Pending());
	owner.Update();
	CHECK(submissions.size() == 1);

	++sourceEdits;
	owner.Update();
	CHECK(submissions.size() == 2);
	CHECK(owner.shaders.Pending());
}

TEST_CASE("Cancelling drops results and queues the set again", "[asyncshaderset]")
{
	FakeShader unpublished, late, current;
	Owner owner;
	owner.Update();
	submissions[0].finish(&unpublished, nullptr);
	owner.shaders.Cancel();
	CHECK(unpublished.references == 0);
	CHECK_FALSE(owner.shaders.Pending());

	owner.Update();
	owner.shaders.Cancel();
	owner.Update();
	REQUIRE(submissions.size() == 3);
	submissions[1].finish(&late, nullptr);
	CHECK(late.references == 0);
	owner.Update();
	CHECK_FALSE(owner.shader);
	CHECK(owner.shaders.Pending());

	submissions[2].finish(&current, nullptr);
	owner.Update();
	CHECK(owner.shader.get() == &current);
}

TEST_CASE("A cache clear that drops a queued compile queues it again", "[asyncshaderset]")
{
	FakeShader shader;
	Owner owner;
	owner.Update();
	++cacheClears;
	CHECK(owner.shaders.Pending());
	owner.Update();
	REQUIRE(submissions.size() == 2);

	submissions[1].finish(&shader, nullptr);
	owner.Update();
	CHECK(owner.shader.get() == &shader);
	++cacheClears;
	owner.Update();
	CHECK(submissions.size() == 2);
}

TEST_CASE("Each shader interface is compiled for its own stage", "[asyncshaderset]")
{
	submissions.clear();
	winrt::com_ptr<ID3D11VertexShader> vertex;
	winrt::com_ptr<ID3D11PixelShader> pixel;
	winrt::com_ptr<ID3D11ComputeShader> compute;
	winrt::com_ptr<ID3D11GeometryShader> geometry;
	winrt::com_ptr<ID3D11HullShader> hull;
	winrt::com_ptr<ID3D11DomainShader> domain;
	Util::AsyncShaderSet set;
	set.Add<ID3D11VertexShader>(vertex, L"a");
	set.Add<ID3D11PixelShader>(pixel, L"a");
	set.Add<ID3D11ComputeShader>(compute, L"a");
	set.Add<ID3D11GeometryShader>(geometry, L"a");
	set.Add<ID3D11HullShader>(hull, L"a");
	set.Add<ID3D11DomainShader>(domain, L"a");
	REQUIRE(submissions.size() == 6);
	for (int index = 0; index < 6; ++index)
		CHECK(submissions[index].stage == index);
}

TEST_CASE("A lazy shader is queued once and skipped until it is ready", "[asyncshaderset][lazyshader]")
{
	FakeShader shader;
	{
		submissions.clear();
		Util::LazyShader<ID3D11ComputeShader> lazy;
		CHECK_FALSE(lazy.Pending());
		CHECK(lazy.Get(L"Blur.hlsl", {}, "cs_5_0", "BlurMain") == nullptr);
		CHECK(lazy.Get(L"Blur.hlsl", {}, "cs_5_0", "BlurMain") == nullptr);
		REQUIRE(submissions.size() == 1);
		CHECK(submissions[0].entry == "BlurMain");
		CHECK(lazy.Pending());
		CHECK_FALSE(lazy);

		submissions[0].finish(&shader, nullptr);
		CHECK(lazy.Pending());
		CHECK(lazy.get() == nullptr);
		lazy.Publish();
		CHECK_FALSE(lazy.Pending());
		CHECK(lazy.get() == &shader);
		CHECK(lazy.Get(L"Blur.hlsl", {}, "cs_5_0", "BlurMain") == &shader);
		CHECK(submissions.size() == 1);
	}
	CHECK(shader.references == 0);
}

TEST_CASE("A failed lazy shader is not pending and waits for a source edit or a reset", "[asyncshaderset][lazyshader]")
{
	submissions.clear();
	Util::LazyShader<ID3D11ComputeShader> lazy;
	lazy.Get(L"Blur.hlsl", {}, "cs_5_0");
	submissions[0].finish(nullptr, nullptr);
	CHECK(lazy.Get(L"Blur.hlsl", {}, "cs_5_0") == nullptr);
	CHECK_FALSE(lazy.Pending());
	CHECK(submissions.size() == 1);

	++sourceEdits;
	lazy.Get(L"Blur.hlsl", {}, "cs_5_0");
	CHECK(submissions.size() == 2);

	lazy.Reset();
	CHECK_FALSE(lazy.Pending());
	lazy.Get(L"Blur.hlsl", {}, "cs_5_0");
	CHECK(submissions.size() == 3);
}
