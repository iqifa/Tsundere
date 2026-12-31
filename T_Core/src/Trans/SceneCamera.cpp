#include"SceneCamera.h"
#include <cmath>

using namespace glm;
const vec3 WorldUp = vec3(0.0f,1.0f,0.0f);


SceneCamera* currentcamera = new SceneCamera(vec3(0.0f, 0.0f, -3.0f));

SceneCamera::SceneCamera()
{

}

SceneCamera::~SceneCamera()
{
}

SceneCamera::SceneCamera(vec3 Pos, vec3 Target, vec3 Up , vec3 Front ) :cameraPos(Pos), cameraTarget(Target), cameraFront(Front), cameraUp(Up)
{

}

SceneCamera::SceneCamera(vec3 Pos) : cameraPos(Pos), cameraFront(vec3(0.0f, 0.0f, 1.0f)), cameraTarget(cameraPos + cameraFront),cameraUp(vec3(0.0f, 1.0f, 0.0f))
{
	
	/*vector<string> texpaths{
		"res/texture/CubeMap/right.jpg",
		"res/texture/CubeMap/left.jpg",
		"res/texture/CubeMap/top.jpg",
		"res/texture/CubeMap/bottom.jpg",
		"res/texture/CubeMap/front.jpg",
		"res/texture/CubeMap/back.jpg"
	};
	skybox= CreateRef<Component::SkyBox>(texpaths);*/
}

mat4 SceneCamera::LookAt(vec3 CameraPos, vec3 TargetPos, vec3 CameraUp = vec3(0.0f, 1.0f, 0.0f))
{
	vec cameraDirection = normalize(TargetPos - CameraPos);
	vec3 cameraRight = normalize(cross(cameraDirection, CameraUp));
	vec3 Up = cross(cameraRight, cameraDirection);
	mat4 Result(1.0f);
	Result[0][0] = cameraRight.x;
	Result[1][0] = cameraRight.y;
	Result[2][0] = cameraRight.z;
	Result[0][1] = Up.x;
	Result[1][1] = Up.y;
	Result[2][1] = Up.z;
	Result[0][2] = -cameraDirection.x;
	Result[1][2] = -cameraDirection.y;
	Result[2][2] = -cameraDirection.z;
	Result[3][0] = -dot(cameraRight, CameraPos);
	Result[3][1] = -dot(Up, CameraPos);
	Result[3][2] = dot(cameraDirection, CameraPos);
	return Result;
}

mat4 SceneCamera::GetViewTarget()
{
	return LookAt(cameraPos, cameraTarget, vec3(0.0f, 1.0f, 0.0f));
}

mat4 SceneCamera::GetViewFront()
{

	return LookAt(cameraPos, cameraPos + cameraFront, WorldUp);
}

mat4 SceneCamera::GetProj()
{
	// Both backends clip Z to [0, 1]. Swapping the planes maps near to 1 and far to 0.
	return glm::perspectiveRH_ZO(radians(fov), m_AspectRatio, far_plane, near_plan);
}

bool SceneCamera::SetClipPlanes(float nearPlane, float farPlane)
{
	if (!std::isfinite(nearPlane) || !std::isfinite(farPlane) || nearPlane <= 0.0f || farPlane <= nearPlane)
		return false;
	near_plan = nearPlane;
	far_plane = farPlane;
	m_PrevSkyValid = false;
	return true;
}

void SceneCamera::SetOrientation(float newYaw, float newPitch)
{
	if (!std::isfinite(newYaw) || !std::isfinite(newPitch))
		return;
	yaw = newYaw;
	pitch = newPitch;
	if (pitch > 89.0f)
		pitch = 89.0f;
	if (pitch < -89.0f)
		pitch = -89.0f;

	vec3 front;
	front.x = cos(radians(yaw)) * cos(radians(pitch));
	front.y = sin(radians(pitch));
	front.z = sin(radians(yaw)) * cos(radians(pitch));

	cameraFront = normalize(front);
	vec3 right = normalize(cross(cameraFront, WorldUp));
	cameraUp = normalize(cross(right, cameraFront));
	cameraTarget = cameraPos + cameraFront;
	m_PrevSkyValid = false;
}

void SceneCamera::SetFov(float newFov)
{
	if (!std::isfinite(newFov))
		return;
	if (newFov < 1.0f)
		newFov = 1.0f;
	if (newFov > 120.0f)
		newFov = 120.0f;
	fov = newFov;
	m_PrevSkyValid = false;
}

void SceneCamera::SetPose(const glm::vec3& pos, float newYaw, float newPitch, float newFov, float nearPlane, float farPlane)
{
	if (std::isfinite(pos.x) && std::isfinite(pos.y) && std::isfinite(pos.z))
		cameraPos = pos;
	SetOrientation(newYaw, newPitch);
	SetFov(newFov);
	SetClipPlanes(nearPlane, farPlane);
}

void SceneCamera::ProcessKeyboard(GLFWwindow* window, float speed)
{
	vec3 cameraUp(0.0f, 1.0f, 0.0f);
	if (glfwGetKey(window, GLFW_KEY_W) == GLFW_PRESS)
		cameraPos += cameraFront * speed;
	if (glfwGetKey(window, GLFW_KEY_A) == GLFW_PRESS)
		cameraPos -= normalize(cross(cameraFront, cameraUp)) * speed;
	if (glfwGetKey(window, GLFW_KEY_S) == GLFW_PRESS)
		cameraPos -= cameraFront * speed;
	if (glfwGetKey(window, GLFW_KEY_D) == GLFW_PRESS)
		cameraPos += normalize(cross(cameraFront, cameraUp)) * speed;
}

void SceneCamera::ProcessMouseLook(float dx, float dy, bool constrainPitch)
{
	dx *= sensitive;
	dy *= sensitive;

	yaw += dx;
	pitch += dy;

	if (constrainPitch)
	{
		if (pitch > 89.0f)
			pitch = 89.0f;
		if (pitch < -89.0f)
			pitch = -89.0f;
	}

	
	//debuglog((unsigned int)this, "cameraID");

	/// <summary>
	/// 问题 ，做完以后记得回来看
	/// </summary>
	vec3 front;
	front.x = cos(radians(yaw)) * cos(radians(pitch));
	front.y = sin(radians(pitch));
	front.z = sin(radians(yaw)) * cos(radians(pitch));

	/*front.x = sin(radians(yaw));
	front.y = sin(radians(pitch));
	front.z = cos(radians(yaw));*/

	cameraFront = normalize(front);
	vec3 Right = normalize(cross(cameraFront, WorldUp));
	cameraUp = normalize(cross(Right, cameraFront));
}
void SceneCamera::ProcessScroll(float delta)
{
	if (fov >= 1.0f && fov <= 45.0f)
		fov -= delta;
	if (fov <= 1.0f)
		fov = 1.0f;
	if (fov >= 45.0f)
		fov = 45.0f;
}
void SceneCamera::RenderSkyBox(RHICommandBuffer& commandBuffer)
{
	if (!skybox)
		return;

	mat4 view = mat4(mat3(GetViewFront()));
	mat4 proj = GetProj();
	const mat4 currentViewProj = proj * view;
	const mat4 previousViewProj = m_PrevSkyValid
		? m_PrevSkyViewProj
		: currentViewProj;

	if (skybox->Draw(commandBuffer, proj, view, previousViewProj))
	{
		m_PrevSkyViewProj = currentViewProj;
		m_PrevSkyValid = true;
	}
}
void SceneCamera::Setx(float x)
{
	cameraPos.x = x;
}

void SceneCamera::Sety(float y)
{
	cameraPos.y = y;
}

void SceneCamera::Setz(float z)
{
	cameraPos.z = z;
}

void SceneCamera::SetPos(vec3 Pos)
{
	cameraPos = Pos;
}

void SceneCamera::SetTarget(vec3 Target)
{
	cameraTarget = Target;
}

float SceneCamera::getx()
{
	return cameraPos.x;
}

float SceneCamera::gety()
{
	return cameraPos.y;
}

float SceneCamera::getz()
{
	return cameraPos.z;
}

vec3 SceneCamera::getpos()
{
	return cameraPos;
}

vec3 SceneCamera::getTarget()
{
	return cameraTarget;
}
vec3 SceneCamera::getFront()
{
	return  cameraFront;
}
