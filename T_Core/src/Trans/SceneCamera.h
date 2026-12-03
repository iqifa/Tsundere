#pragma once
#ifndef CAMERA
#define CAMERA

#include "Platform/RHI/RHICommandBuffer.h"
#include"HeadLine.h"
#include"Scene/SkyBox.h"


class T_API SceneCamera {
public:
	SceneCamera();
	~SceneCamera();

	SceneCamera(glm::vec3 Pos, glm::vec3 Target,glm::vec3 Up = glm::vec3(0.0f, 1.0f, 0.0f),glm::vec3 Front = glm::vec3(0.0f, 0.0f, 1.0f));
	SceneCamera(glm::vec3 Pos);
	glm::mat4 LookAt(glm::vec3 CameraPos, glm::vec3 TargetPos, glm::vec3 Up);
	glm::mat4 GetViewTarget();
	glm::mat4 GetViewFront();
	glm::mat4 GetProj();

	void Setx(float x);
	void Sety(float y);
	void Setz(float z);
	void SetPos(glm::vec3 Pos);
	void SetTarget(glm::vec3 Target);
	void SetAspect(float w, float h) { m_AspectRatio = w / h; }

	float getx();
	float gety();
	float getz();
	glm::vec3 getpos();
	glm::vec3 getTarget();
	glm::vec3 getFront();
	float getYaw() const { return yaw; }
	float getPitch() const { return pitch; }
	float getFov() const { return fov; }
	float getFar() const { return far_plane; }
	float getNear() const { return near_plan; }
	void SetOrientation(float newYaw, float newPitch);
	void SetFov(float newFov);
	bool SetClipPlanes(float nearPlane, float farPlane);
	void SetPose(const glm::vec3& pos, float newYaw, float newPitch, float newFov, float nearPlane, float farPlane);
	static constexpr float DefaultNear = 0.1f;
	static constexpr float DefaultFar = 1000.0f;

	void ProcessKeyboard(GLFWwindow* window, float speed);
	void ProcessMouseLook(float dx, float dy, bool constrainPitch = true);
	void ProcessScroll(float delta);
	float m_AspectRatio = 1.125f;
	void RenderSkyBox(RHICommandBuffer& commandBuffer);
	uint64_t SkyboxAssetUid = 0;
	uint64_t SkyboxAssetRevision = 0;
private:
	glm::vec3 cameraPos;
	glm::vec3 cameraTarget;
	glm::vec3 cameraFront;
	glm::vec3 cameraUp;
	float yaw=90.0f, pitch=0.0f, roll = 0.0f,fov=45.0f;
	float far_plane = DefaultFar, near_plan = DefaultNear;
	float sensitive=0.1f;

	// Previous frame's rotation-only proj*view for the skybox, so SkyBox.shader
	// can write motion vectors. Sky pixels with zero velocity make TAA reuse
	// history from the old camera orientation, which shows up as smearing.
	glm::mat4 m_PrevSkyViewProj = glm::mat4(1.0f);
	bool m_PrevSkyValid = false;

public:
	Ref<SkyBox>skybox;
};
extern T_API SceneCamera* currentcamera;
#endif // !CAMERA
